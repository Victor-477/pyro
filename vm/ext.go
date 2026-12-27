// ext.go — natives that need more than the standard library's encodings:
// SQLite (126–129), and what talking to a government or bank API takes:
// digests, PKCS#12 certificates and HTTPS with a client certificate (130–135).
//
// SQLite is reached through database/sql; the driver itself is linked by
// ext_sqlite.go, so a VM built without network still compiles without it and
// db_open says why it cannot work.
package main

import (
	"context"
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha1"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"database/sql"
	"encoding/base64"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

// Set by ext_sqlite.go and ext_pkcs12.go when they are part of the build.
var sqliteDriver = ""
var forbidAttach func(*sql.Conn) error
var decodePFX func(data []byte, password string) (any, *x509.Certificate, []*x509.Certificate, error)

// ── SQLite ──────────────────────────────────────────────────

// One pinned connection per handle: BEGIN/COMMIT and PRAGMAs are per
// connection, and a pool would spread them over several.
type dbHandle struct {
	pool  *sql.DB
	conn  *sql.Conn
	depth int // childDepth of the program that opened it
}

var (
	dbMu   sync.Mutex
	dbs    = map[int64]*dbHandle{}
	dbNext int64
)

func dbGet(v Value) (*dbHandle, string) {
	// Handles are small integers: a child program must not reach its parent's
	// database by guessing one.
	h := dbs[nativeInt(v)]
	if h == nil || h.depth != childDepth {
		return nil, "[Cryo DB] invalid or closed database handle"
	}
	return h, ""
}

// Drops what a child program left behind, once childDepth is back to its parent's.
func dropChildHandles() {
	dbMu.Lock()
	for id, h := range dbs {
		if h.depth > childDepth {
			delete(dbs, id)
			h.conn.Close()
			h.pool.Close()
		}
	}
	dbMu.Unlock()
	reqMu.Lock()
	for id, r := range reqs {
		if r.depth > childDepth {
			delete(reqs, id)
		}
	}
	reqMu.Unlock()
}

func dbParams(v Value) []any {
	if v.arr == nil {
		return nil
	}
	out := make([]any, len(*v.arr))
	for i, p := range *v.arr {
		switch p.k {
		case kNull:
			out[i] = nil
		case kInt:
			out[i] = p.i
		case kFloat:
			out[i] = p.f
		default:
			out[i] = p.String()
		}
	}
	return out
}

// Every column comes back as text, so a row is a map<string,string>. NULL is
// "": SQL has coalesce() and typeof() for whoever must tell them apart.
func dbText(x any) string {
	switch t := x.(type) {
	case nil:
		return ""
	case []byte:
		return string(t)
	case string:
		return t
	case int64:
		return strconv.FormatInt(t, 10)
	case float64:
		return vFloat(t).String()
	case bool:
		if t {
			return "1"
		}
		return "0"
	case time.Time:
		return t.UTC().Format(time.RFC3339Nano)
	}
	return fmt.Sprint(x)
}

func dbNative(id int, a []Value) (Value, string) {
	dbMu.Lock()
	defer dbMu.Unlock()
	ctx := context.Background()
	fail := func(what string, err error) (Value, string) {
		return vNull(), "[Cryo DB] " + what + ": " + err.Error()
	}
	switch id {
	case 126: // db_open(path) -> handle
		path := a[0].String()
		if path != ":memory:" {
			capFS(false, path, "db_open()")
		}
		if sqliteDriver == "" {
			return vNull(), "[Cryo DB] this VM was built without SQLite: rebuild it with network access"
		}
		// The path is a file name, never a URI: `?` in it would be read as options.
		if strings.HasPrefix(path, "file:") || strings.Contains(path, "?") {
			return vNull(), "[Cryo DB] db_open: the path must be a plain file name"
		}
		pool, err := sql.Open(sqliteDriver, path)
		if err != nil {
			return fail("db_open", err)
		}
		pool.SetMaxOpenConns(1)
		conn, err := pool.Conn(ctx)
		if err == nil {
			// Reads the header: a file that is not a database fails here.
			_, err = conn.ExecContext(ctx, "PRAGMA busy_timeout=3000; PRAGMA foreign_keys=ON; SELECT count(*) FROM sqlite_master")
		}
		// ATTACH and VACUUM INTO name other files inside the SQL, where capFS
		// cannot see them.
		if err == nil && (sandboxed || policy.active || artifact.active) {
			err = forbidAttach(conn)
		}
		if err != nil {
			pool.Close()
			return fail("db_open", err)
		}
		dbNext++
		dbs[dbNext] = &dbHandle{pool, conn, childDepth}
		return vInt(dbNext), ""
	case 127: // db_exec(db, sql, params) -> rows changed
		h, e := dbGet(a[0])
		if e != "" {
			return vNull(), e
		}
		r, err := h.conn.ExecContext(ctx, a[1].String(), dbParams(a[2])...)
		if err != nil {
			return fail("db_exec", err)
		}
		n, _ := r.RowsAffected()
		return vInt(n), ""
	case 128: // db_query(db, sql, params) -> map<string,string>[]
		h, e := dbGet(a[0])
		if e != "" {
			return vNull(), e
		}
		rows, err := h.conn.QueryContext(ctx, a[1].String(), dbParams(a[2])...)
		if err != nil {
			return fail("db_query", err)
		}
		defer rows.Close()
		cols, err := rows.Columns()
		if err != nil {
			return fail("db_query", err)
		}
		out := []Value{}
		cells := make([]any, len(cols))
		ptrs := make([]any, len(cols))
		for i := range cells {
			ptrs[i] = &cells[i]
		}
		for rows.Next() {
			if err := rows.Scan(ptrs...); err != nil {
				return fail("db_query", err)
			}
			m := make(map[any]Value, len(cols))
			for i, c := range cols {
				m[c] = vStr(dbText(cells[i]))
			}
			out = append(out, vMap(m))
		}
		if err := rows.Err(); err != nil {
			return fail("db_query", err)
		}
		return vArr(out), ""
	case 129: // db_close(db) -> null
		if h, _ := dbGet(a[0]); h != nil {
			delete(dbs, nativeInt(a[0]))
			h.conn.Close()
			if err := h.pool.Close(); err != nil {
				return fail("db_close", err)
			}
		}
		return vNull(), ""
	}
	return vNull(), fmt.Sprintf("unknown db native: id=%d", id)
}

// ── certificates, signatures and mutual TLS ─────────────────

func hashOf(alg string, data []byte) (crypto.Hash, []byte, error) {
	switch strings.ToLower(alg) {
	case "sha1": // broken for new designs; XML-DSig profiles still demand it
		h := sha1.Sum(data)
		return crypto.SHA1, h[:], nil
	case "sha256":
		h := sha256.Sum256(data)
		return crypto.SHA256, h[:], nil
	}
	return 0, nil, fmt.Errorf("unsupported digest %q (use sha1 or sha256)", alg)
}

func loadPFX(path, password string) (*rsa.PrivateKey, *x509.Certificate, []*x509.Certificate, error) {
	if decodePFX == nil {
		return nil, nil, nil, errors.New("this VM was built without PKCS#12: rebuild it with network access")
	}
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, nil, nil, err
	}
	key, cert, chain, err := decodePFX(data, password)
	if err != nil {
		return nil, nil, nil, err
	}
	k, ok := key.(*rsa.PrivateKey)
	if !ok {
		return nil, nil, nil, errors.New("the certificate's key is not RSA")
	}
	return k, cert, chain, nil
}

func netNative(id int, a []Value) (Value, string) {
	switch id {
	case 130: // digest_b64(alg, data) -> base64
		_, h, err := hashOf(a[0].String(), []byte(a[1].String()))
		if err != nil {
			return vNull(), "[Cryo Crypto] digest_b64: " + err.Error()
		}
		return vStr(base64.StdEncoding.EncodeToString(h)), ""
	case 131: // pfx_info(path, password) -> map
		capFS(true, a[0].String(), "pfx_info()")
		_, c, _, err := loadPFX(a[0].String(), a[1].String())
		if err != nil {
			return vNull(), "[Cryo Crypto] pfx_info: " + err.Error()
		}
		return vMap(map[any]Value{
			"subject":    vStr(c.Subject.CommonName),
			"issuer":     vStr(c.Issuer.CommonName),
			"serial":     vStr(c.SerialNumber.String()),
			"not_before": vStr(strconv.FormatInt(c.NotBefore.UnixMilli(), 10)),
			"not_after":  vStr(strconv.FormatInt(c.NotAfter.UnixMilli(), 10)),
			"cert_b64":   vStr(base64.StdEncoding.EncodeToString(c.Raw)),
		}), ""
	case 132: // pfx_sign(path, password, alg, data) -> base64 (RSA PKCS#1 v1.5)
		capFS(true, a[0].String(), "pfx_sign()")
		k, _, _, err := loadPFX(a[0].String(), a[1].String())
		if err != nil {
			return vNull(), "[Cryo Crypto] pfx_sign: " + err.Error()
		}
		alg, h, err := hashOf(a[2].String(), []byte(a[3].String()))
		if err != nil {
			return vNull(), "[Cryo Crypto] pfx_sign: " + err.Error()
		}
		sig, err := rsa.SignPKCS1v15(rand.Reader, k, alg, h)
		if err != nil {
			return vNull(), "[Cryo Crypto] pfx_sign: " + err.Error()
		}
		return vStr(base64.StdEncoding.EncodeToString(sig)), ""
	case 133: // http_request(method, url, headers, body, options) -> {status, body, error}
		httpCaps(a[1].String(), a[4], "http_request()")
		return httpRequest(a[0].String(), a[1].String(), a[2], a[3].String(), a[4]), ""
	case 134: // http_start(method, url, headers, body, options) -> ticket
		httpCaps(a[1].String(), a[4], "http_start()")
		method, url, body := a[0].String(), a[1].String(), a[3].String()
		headers, options := copyMap(a[2]), copyMap(a[4])
		done := make(chan Value, 1)
		reqMu.Lock()
		reqNext++
		id := reqNext
		reqs[id] = pendingReq{done, childDepth}
		reqMu.Unlock()
		go func() { done <- httpRequest(method, url, headers, body, options) }()
		return vInt(id), ""
	case 135: // http_poll(ticket) -> the http_request answer, or {} while it runs
		id := nativeInt(a[0])
		reqMu.Lock()
		defer reqMu.Unlock()
		r, ok := reqs[id]
		if !ok || r.depth != childDepth {
			return vNull(), "[Cryo HTTP] http_poll: unknown or already delivered ticket"
		}
		select {
		case v := <-r.done:
			delete(reqs, id)
			return v, ""
		default:
			return vMap(map[any]Value{}), ""
		}
	}
	return vNull(), fmt.Sprintf("unknown native: id=%d", id)
}

// Requests started by http_start and not yet collected by http_poll.
type pendingReq struct {
	done  chan Value
	depth int // childDepth of the program that started it
}

var (
	reqMu   sync.Mutex
	reqs    = map[int64]pendingReq{}
	reqNext int64
)

// The program may change the map while the request still reads it.
func copyMap(v Value) Value {
	m := make(map[any]Value, len(v.m))
	for k, x := range v.m {
		m[k] = x
	}
	return vMap(m)
}

func httpOpt(options Value, name string) string {
	if v, ok := options.m[name]; ok {
		return v.String()
	}
	return ""
}

// Everything a request may touch, checked before it starts: a denial ends the
// program, which the goroutine of http_start cannot do.
func httpCaps(url string, options Value, what string) {
	capNet(url, what)
	for _, name := range []string{"pfx", "ca_pem"} {
		if p := httpOpt(options, name); p != "" {
			capFS(true, p, what)
		}
	}
}

// Never throws: a network failure is an everyday answer, not a fault.
// options: timeout_ms (15000), pfx + pfx_password (client certificate),
// ca_pem (path of extra trusted roots, added to the system's).
func httpRequest(method, url string, headers Value, body string, options Value) Value {
	answer := func(status int, body, e string) Value {
		return vMap(map[any]Value{"status": vStr(strconv.Itoa(status)), "body": vStr(body), "error": vStr(e)})
	}
	opt := func(name string) string { return httpOpt(options, name) }
	timeout := 15 * time.Second
	if ms, err := strconv.Atoi(opt("timeout_ms")); err == nil && ms > 0 {
		timeout = time.Duration(ms) * time.Millisecond
	}
	// Some government endpoints ask for the certificate only after the
	// request line, by renegotiating a TLS 1.2 session.
	cfg := &tls.Config{MinVersion: tls.VersionTLS12, Renegotiation: tls.RenegotiateOnceAsClient}
	if p := opt("pfx"); p != "" {
		k, c, chain, err := loadPFX(p, opt("pfx_password"))
		if err != nil {
			return answer(0, "", "client certificate: "+err.Error())
		}
		raw := [][]byte{c.Raw}
		for _, x := range chain {
			raw = append(raw, x.Raw)
		}
		cert := tls.Certificate{Certificate: raw, PrivateKey: k, Leaf: c}
		// Always send it: the issuers a server lists are often incomplete.
		cfg.GetClientCertificate = func(*tls.CertificateRequestInfo) (*tls.Certificate, error) { return &cert, nil }
	}
	if p := opt("ca_pem"); p != "" {
		pem, err := os.ReadFile(p)
		if err != nil {
			return answer(0, "", "ca_pem: "+err.Error())
		}
		roots, err := x509.SystemCertPool()
		if err != nil {
			roots = x509.NewCertPool()
		}
		if !roots.AppendCertsFromPEM(pem) {
			return answer(0, "", "ca_pem: no certificate in "+p)
		}
		cfg.RootCAs = roots
	}
	req, err := http.NewRequest(method, url, strings.NewReader(body))
	if err != nil {
		return answer(0, "", err.Error())
	}
	for k, v := range headers.m {
		req.Header.Set(fmt.Sprint(k), v.String())
	}
	tr := &http.Transport{Proxy: http.ProxyFromEnvironment, TLSClientConfig: cfg, DisableKeepAlives: true}
	client := &http.Client{Transport: tr, Timeout: timeout,
		// The body may be signed or fiscal: never replay it somewhere else.
		CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	resp, err := client.Do(req)
	if err != nil {
		return answer(0, "", err.Error())
	}
	defer resp.Body.Close()
	const limit = 32 << 20
	data, err := io.ReadAll(io.LimitReader(resp.Body, limit+1))
	if err != nil {
		return answer(resp.StatusCode, "", err.Error())
	}
	if len(data) > limit {
		return answer(resp.StatusCode, "", "response larger than 32 MB")
	}
	return answer(resp.StatusCode, string(data), "")
}

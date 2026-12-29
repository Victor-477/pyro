// ============================================================
//  Pyro VM — executes the custom target language .pyro (bytecode)
//
//  The .pyro is NOT Go/C/asm: it is Pyro's custom bytecode, with an
//  instruction set (ISA) invented in the project. This VM,
//  stack-based, loads the file and executes it on the machine.
//
//  Usage: pyrovm program.pyro
// ============================================================
package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/aes"
	"crypto/cipher"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"net/url"
	"path/filepath"
	"os/exec"
	"runtime"
	"os"
	"runtime/pprof"
	"reflect"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode/utf8"
)

// HTTP client shared by http_get/http_post. Its Timeout is refreshed from
// PYRO_HTTP_CLIENT_TIMEOUT_MS on every call (see httpEnvTimeout).
var httpClient = &http.Client{Timeout: 15 * time.Second}

// HTTP deadlines (ESCOPO L-09 / L-18), mirrored by pyro_runtime.c:
//
//	PYRO_HTTP_TIMEOUT_MS         server: read a request / write a response (10000)
//	PYRO_HTTP_CLIENT_TIMEOUT_MS  http_get/http_post, whole exchange (15000)
//
// The server deadline is ABSOLUTE for the whole request, so a client trickling
// one byte at a time cannot hold the sequential accept loop either.
const (
	httpServerTimeoutMs = 10000
	httpClientTimeoutMs = 15000
	httpMaxHeader       = 65535            // the C VM's request buffer
	httpMaxBody         = 64 * 1024 * 1024 // request bodies above this are refused
)

func httpEnvTimeout(name string, dfltMs int64) time.Duration {
	ms := dfltMs
	if s := os.Getenv(name); s != "" {
		if v, err := strconv.ParseInt(s, 10, 64); err == nil && v > 0 {
			ms = v
		}
	}
	return time.Duration(ms) * time.Millisecond
}

func httpServerTimeout() time.Duration {
	return httpEnvTimeout("PYRO_HTTP_TIMEOUT_MS", httpServerTimeoutMs)
}

var stdin = bufio.NewReader(os.Stdin)

// ── capability policy (roadmap 11.11) ──────────────────────
//
// `sandboxed` alone means "refuse everything gated". A POLICY refines that:
// deny by default, then grant named capabilities. The point is that a program
// which needs to read ./data and reach one host can be given exactly that,
// instead of the all-or-nothing choice that pushes people to run unsandboxed.
type capPolicy struct {
	active   bool
	fsRead   []string
	fsWrite  []string
	net      []string
	exec     []string
	env      []string
}

var policy capPolicy          // from PYRO_POLICY (the operator)
var artifact capPolicy        // from the .pyro itself (the author, 11.12)

// Both must allow. The artifact says what the program asked for; the operator
// may narrow it but never widen it.
func bothAllow(pick func(capPolicy) []string, ok func([]string) bool) bool {
	for _, pol := range []capPolicy{policy, artifact} {
		if pol.active && !ok(pick(pol)) {
			return false
		}
	}
	return policy.active || artifact.active
}

func parsePolicyInto(dst *capPolicy, spec string) {
	*dst = capPolicy{active: true}
	for _, clause := range strings.Split(spec, ";") {
		clause = strings.TrimSpace(clause)
		if clause == "" {
			continue
		}
		key, val, ok := strings.Cut(clause, "=")
		if !ok {
			fatal("PYRO_POLICY: expected key=value in clause: " + clause)
		}
		items := []string{}
		for _, it := range strings.Split(val, ",") {
			if it = strings.TrimSpace(it); it != "" {
				items = append(items, it)
			}
		}
		switch strings.TrimSpace(key) {
		case "fs.read":
			dst.fsRead = append(dst.fsRead, items...)
		case "fs.write":
			dst.fsWrite = append(dst.fsWrite, items...)
		case "net":
			dst.net = append(dst.net, items...)
		case "exec":
			dst.exec = append(dst.exec, items...)
		case "env":
			dst.env = append(dst.env, items...)
		default:
			fatal("policy: unknown capability '" + key +
				"' (known: fs.read, fs.write, net, exec, env)")
		}
	}
}

// denied reports the refusal the same way everywhere: what was attempted, and
// WHICH capability would have allowed it. A flat "blocked by sandbox policy"
// tells the operator nothing about what to grant.
func denied(what, capability, subject string) {
	if !policy.active && !artifact.active {
		fatal("[Cryo Security] Sandbox: " + what + " blocked by sandbox policy")
	}
	fatal("[Cryo Security] Sandbox: " + what + " denied for " + subject +
		" — grant it with " + capability + " in PYRO_POLICY")
}

// Phase 23 — Hard security & anti-exploit resource limits.
const (
	maxThreadsLimit   = 128
	maxChildDepth     = 8
	maxFBufElems      = 16 * 1024 * 1024 // 128 MB max per fbuf
	maxFBufHandles    = 256
	maxSurfDim        = 8192
	maxSurfPixels     = 16 * 1024 * 1024 // 16 megapixels max
	maxSurfHandles    = 128
	maxChanCap        = 65536
	maxChanHandles    = 1024
	maxRepeatBytes    = 32 * 1024 * 1024 // 32 MB max string repeat
	maxHTTPRespBytes  = 32 * 1024 * 1024 // 32 MB max HTTP body
	maxPolyglotBytes  = 16 * 1024 * 1024 // 16 MB max stdout/stderr
	polyglotTimeout   = 30 * time.Second
)

var (
	vmMaxSteps   int64
	vmTimeoutMs  int64
	vmDeadline   time.Time
)

type limitedBuffer struct {
	buf bytes.Buffer
	max int
}

func (l *limitedBuffer) Write(p []byte) (int, error) {
	rem := l.max - l.buf.Len()
	if rem > 0 {
		if len(p) > rem {
			l.buf.Write(p[:rem])
		} else {
			l.buf.Write(p)
		}
	}
	return len(p), nil
}

func resolveRealPath(target string) (string, bool) {
	if strings.ContainsRune(target, 0) {
		return "", false
	}
	abs, err := filepath.Abs(target)
	if err != nil {
		return "", false
	}
	abs = filepath.Clean(abs)
	if resolved, err := filepath.EvalSymlinks(abs); err == nil {
		abs = filepath.Clean(resolved)
	} else {
		// Target may not exist yet (e.g. write_file): resolve its parent dir
		// so a symlinked directory cannot escape a granted root.
		dir := filepath.Dir(abs)
		base := filepath.Base(abs)
		if rdir, derr := filepath.EvalSymlinks(dir); derr == nil {
			abs = filepath.Clean(filepath.Join(rdir, base))
		}
	}
	return abs, true
}

// pathAllowed: the cleaned, symlink-resolved absolute path must sit inside one
// of the granted roots. Rejects NUL bytes, symlink escapes, and case-bypass on Windows.
func pathAllowed(roots []string, target string) bool {
	abs, ok := resolveRealPath(target)
	if !ok {
		return false
	}
	cmpAbs := abs
	if runtime.GOOS == "windows" {
		cmpAbs = strings.ToLower(cmpAbs)
	}
	for _, r := range roots {
		if r == "*" {
			return true
		}
		ra, rok := resolveRealPath(r)
		if !rok {
			continue
		}
		cmpRa := ra
		if runtime.GOOS == "windows" {
			cmpRa = strings.ToLower(cmpRa)
		}
		if cmpAbs == cmpRa || strings.HasPrefix(cmpAbs, cmpRa+string(filepath.Separator)) {
			return true
		}
	}
	return false
}

func listed(items []string, want string) bool {
	for _, it := range items {
		if it == "*" || strings.EqualFold(it, want) {
			return true
		}
	}
	return false
}

// hostOf pulls the host out of a URL for the net allowlist. A URL we cannot
// parse is refused rather than allowed — failing open here would defeat the
// allowlist entirely.
func hostOf(rawurl string) string {
	u, err := url.Parse(rawurl)
	if err != nil || u.Host == "" {
		return ""
	}
	return u.Hostname()
}

// The five gates. Each aborts with a message naming the capability.
func capFS(read bool, path, what string) {
	if strings.ContainsRune(path, 0) {
		fatal("[Cryo Security] InvalidPath: NUL byte rejected in " + what)
	}
	if !sandboxed && !policy.active && !artifact.active {
		return
	}
	name := "fs.write"
	pick := func(p capPolicy) []string { return p.fsWrite }
	if read {
		name = "fs.read"
		pick = func(p capPolicy) []string { return p.fsRead }
	}
	if !bothAllow(pick, func(roots []string) bool { return pathAllowed(roots, path) }) {
		denied(what, name+"="+path, path)
	}
}

func capNet(target, what string) {
	if !sandboxed && !policy.active && !artifact.active {
		return
	}
	host := hostOf(target)
	if host == "" {
		host = target
	}
	if !bothAllow(func(p capPolicy) []string { return p.net },
		func(l []string) bool { return listed(l, host) }) {
		denied(what, "net="+host, host)
	}
}

func capExec(cmd, what string) {
	if !sandboxed && !policy.active && !artifact.active {
		return
	}
	bin := cmd
	if f := strings.Fields(cmd); len(f) > 0 {
		bin = filepath.Base(f[0])
	}
	if !bothAllow(func(p capPolicy) []string { return p.exec },
		func(l []string) bool { return listed(l, bin) }) {
		denied(what, "exec="+bin, bin)
	}
}

func capEnv(name, what string) {
	if !sandboxed && !policy.active && !artifact.active {
		return
	}
	if !bothAllow(func(p capPolicy) []string { return p.env },
		func(l []string) bool { return listed(l, name) }) {
		denied(what, "env="+name, name)
	}
}

// ── HTTP server (roadmap 11.6) ─────────────────────────────
// One listener and one in-flight connection: requests are served strictly one
// at a time, which is what makes this safe without locking the VM. Must mirror
// pyro_runtime.c exactly, including the request map's keys.
// 11.9 — assets embedded in the .pyro, name -> contents.
var assets = map[string]string{}

var httpListener net.Listener
var httpConn net.Conn

// httpParseRequest reads one HTTP/1.1 request and splits it into the four
// fields the request map exposes. Deliberately minimal and written to behave
// identically to the C implementation.
func httpParseRequest(c net.Conn) (method, path, query, body string, hdrs map[string]string, ok bool) {
	hdrs = map[string]string{}
	r := bufio.NewReader(c)
	line, err := r.ReadString('\n')
	if err != nil {
		return "", "", "", "", hdrs, false
	}
	parts := strings.Fields(strings.TrimSpace(line))
	if len(parts) < 2 || len(line) > httpMaxHeader {
		return "", "", "", "", hdrs, false
	}
	method, target := parts[0], parts[1]
	if i := strings.IndexByte(target, '?'); i >= 0 {
		path, query = target[:i], target[i+1:]
	} else {
		path = target
	}
	length := 0
	headerBytes := len(line)
	for {
		h, err := r.ReadString('\n')
		if err != nil {
			return "", "", "", "", hdrs, false
		}
		if headerBytes += len(h); headerBytes > httpMaxHeader {
			return "", "", "", "", hdrs, false
		}
		h = strings.TrimSpace(h)
		if h == "" {
			break
		}
		if k, v, found := strings.Cut(h, ":"); found {
			name := strings.ToLower(strings.TrimSpace(k))
			val := strings.TrimSpace(v)
			hdrs[name] = val
			if name == "content-length" {
				length, _ = strconv.Atoi(val)
			}
		}
	}
	if length > httpMaxBody {
		return "", "", "", "", hdrs, false
	}
	if length > 0 {
		buf := make([]byte, length)
		if _, err := io.ReadFull(r, buf); err != nil {
			return "", "", "", "", hdrs, false
		}
		body = string(buf)
	}
	return method, path, query, body, hdrs, true
}

// unhex: one hex digit -> its value. Shared by url_decode so the two
// engines cannot drift on what counts as a valid escape.
func unhex(c byte) (byte, bool) {
	switch {
	case c >= '0' && c <= '9':
		return c - '0', true
	case c >= 'a' && c <= 'f':
		return c - 'a' + 10, true
	case c >= 'A' && c <= 'F':
		return c - 'A' + 10, true
	}
	return 0, false
}

func httpStatusText(code int64) string {
	switch code {
	case 200:
		return "OK"
	case 201:
		return "Created"
	case 204:
		return "No Content"
	case 400:
		return "Bad Request"
	case 401:
		return "Unauthorized"
	case 403:
		return "Forbidden"
	case 404:
		return "Not Found"
	case 405:
		return "Method Not Allowed"
	case 500:
		return "Internal Server Error"
	default:
		return "Status"
	}
}

// ── Opcodes (mirrors burnout/codegen_pyro.py) ──────────────
const (
	opHALT    = 0x00
	opCONST   = 0x01
	opTRUE    = 0x02
	opFALSE   = 0x03
	opNULL    = 0x04
	opPOP     = 0x05
	opLOAD    = 0x06
	opSTORE   = 0x07
	opADD     = 0x10
	opSUB     = 0x11
	opMUL     = 0x12
	opDIV     = 0x13
	opMOD     = 0x14
	opNEG     = 0x15
	opBAND    = 0x16
	opBOR     = 0x17
	opBXOR    = 0x18
	opSHL     = 0x19
	opSHR     = 0x1A
	opBNOT    = 0x1B
	opEQ      = 0x20
	opNE      = 0x21
	opLT      = 0x22
	opGT      = 0x23
	opLE      = 0x24
	opGE      = 0x25
	opNOT     = 0x26
	opJMP     = 0x30
	opJMPF    = 0x31
	opJMPT    = 0x32
	opCALL    = 0x40
	opRET     = 0x41
	opPUSHFN     = 0x42 // u16 funcidx -> push a function value
	opCALLVALUE  = 0x43 // u8 argc -> call the function value beneath the args
	opCLOSURE    = 0x44 // u16 funcidx, u8 ncap -> pop ncap values into a closure
	opPRINT   = 0x50
	opASSERT  = 0x51
	opPRINTLN = 0x52
	opNEWARR  = 0x60
	opNEWMAP  = 0x61
	opINDEX   = 0x62
	opSETIDX  = 0x63
	opLEN     = 0x64
	opAPPEND  = 0x65
	opHAS     = 0x66
	opKEYS    = 0x67
	opNATIVE   = 0x70 // u8 id, u8 argc — native builtin (table in native())
	opTRYPUSH  = 0x71 // i16 rel (catch), u16 slot (catch var; 0xFFFF = none)
	opTRYPOP   = 0x72 // removes the exception handler from the top
	opTHROW    = 0x73 // pop value -> unwinds to the nearest handler
	opCOALESCE = 0x74 // pop b, a -> a if a != null, else b (??)
	opUNWRAP   = 0x75 // pop a -> a if a != null, else aborts (x!)
	// Roadmap 11.1 — module state. Top-level `var` declarations live in a
	// globals array instead of being locals of main, which is what lets a
	// function read and assign them. Operand is a u16 slot index.
	opGETGLOBAL = 0x76
	opSETGLOBAL = 0x77
	// Roadmap 12.5 — concurrency. opSPAWN pops a function value (a closure over
	// the spawned expression) and starts a task; opAWAIT pops a future and
	// yields until that task has produced its value.
	opSPAWN = 0x78
	opAWAIT = 0x79
)

const noSlot = 0xFFFF

// value types
const (
	kInt = iota
	kFloat
	kBool
	kStr
	kNull
	kArray // *[]Value (reference: push/setidx mutate the shared array)
	kMap   // map[any]Value (structs also use this type)
	kFunc  // first-class function value (i = function index)
	kFuture // 12.5 — a spawned task's result (i = task id)
)

type Value struct {
	k   byte
	i   int64
	f   float64
	b   bool
	s   string
	arr *[]Value
	m   map[any]Value
}

func vInt(i int64) Value      { return Value{k: kInt, i: i} }
func vFloat(f float64) Value  { return Value{k: kFloat, f: f} }
func vBool(b bool) Value      { return Value{k: kBool, b: b} }
func vStr(s string) Value     { return Value{k: kStr, s: s} }
func vNull() Value            { return Value{k: kNull} }
func vArr(a []Value) Value    { return Value{k: kArray, arr: &a} }
func vMap(m map[any]Value) Value { return Value{k: kMap, m: m} }
func vFunc(idx int64) Value    { return Value{k: kFunc, i: idx} }
func vFuture(id int64) Value  { return Value{k: kFuture, i: id} }

// vClosure: a function value carrying captured values (captured BY VALUE).
// They are copied into the leading locals of the callee by opCALLVALUE.
func vClosure(idx int64, captured []Value) Value {
	return Value{k: kFunc, i: idx, arr: &captured}
}

// comparable key (Go) from a Value
func keyOf(v Value) any {
	switch v.k {
	case kInt:
		return v.i
	case kStr:
		return v.s
	case kBool:
		return v.b
	case kFloat:
		return v.f
	default:
		return nil
	}
}

// rebuilds a Value from a map key
func keyToValue(k any) Value {
	switch t := k.(type) {
	case int64:
		return vInt(t)
	case string:
		return vStr(t)
	case bool:
		return vBool(t)
	case float64:
		return vFloat(t)
	default:
		return vNull()
	}
}

func (v Value) truthy() bool {
	switch v.k {
	case kBool:
		return v.b
	case kInt:
		return v.i != 0
	case kFloat:
		return v.f != 0
	case kStr:
		return v.s != ""
	case kArray:
		return len(*v.arr) > 0
	case kMap:
		return len(v.m) > 0
	case kFunc:
		return true
	default:
		return false
	}
}

func (v Value) asFloat() float64 {
	if v.k == kFloat {
		return v.f
	}
	return float64(v.i)
}

// nativeInt reads a Value as int64 for integer-only natives (gcd, repeat count).
func nativeInt(v Value) int64 {
	if v.k == kInt {
		return v.i
	}
	return int64(v.asFloat())
}

func isASCII(s string) bool {
	for i := 0; i < len(s); i++ {
		if s[i] >= utf8.RuneSelf {
			return false
		}
	}
	return true
}

func utf8CharAt(s string, idx int64) (string, bool) {
	if idx < 0 {
		return "", false
	}
	if idx < int64(len(s)) {
		ascii := true
		for j := int64(0); j <= idx; j++ {
			if s[j] >= utf8.RuneSelf {
				ascii = false
				break
			}
		}
		if ascii {
			return s[idx : idx+1], true
		}
	}
	var pos int64
	for bp := 0; bp < len(s); {
		_, sz := utf8.DecodeRuneInString(s[bp:])
		if pos == idx {
			return s[bp : bp+sz], true
		}
		bp += sz
		pos++
	}
	return "", false
}

func utf8CharSlice(s string, start, end int64) string {
	if isASCII(s) {
		n := int64(len(s))
		if start < 0 {
			start = 0
		}
		if end > n {
			end = n
		}
		if start >= end {
			return ""
		}
		return s[start:end]
	}
	if start < 0 {
		start = 0
	}
	if end <= start {
		return ""
	}
	byteStart, byteEnd := len(s), len(s)
	var ci int64
	for bp := 0; bp < len(s); {
		if ci == start {
			byteStart = bp
		}
		if ci == end {
			byteEnd = bp
			break
		}
		_, sz := utf8.DecodeRuneInString(s[bp:])
		bp += sz
		ci++
	}
	if byteStart >= len(s) || byteStart >= byteEnd {
		return ""
	}
	return s[byteStart:byteEnd]
}

func utf8Substr(s string, start, n int64) string {
	if isASCII(s) {
		ln := int64(len(s))
		if start < 0 {
			start = 0
		}
		if start > ln {
			start = ln
		}
		if n < 0 {
			return s[start:]
		}
		end := ln
		if n < ln-start {
			end = start + n
		}
		return s[start:end]
	}
	if start < 0 {
		start = 0
	}
	if n == 0 {
		return ""
	}
	if n < 0 {
		var ci int64
		for bp := 0; bp < len(s); {
			if ci == start {
				return s[bp:]
			}
			_, sz := utf8.DecodeRuneInString(s[bp:])
			bp += sz
			ci++
		}
		return ""
	}
	byteStart, byteEnd := len(s), len(s)
	var ci, taken int64
	started := false
	for bp := 0; bp < len(s); {
		if !started && ci == start {
			byteStart = bp
			started = true
		}
		if started {
			if taken == n {
				byteEnd = bp
				break
			}
			taken++
		}
		_, sz := utf8.DecodeRuneInString(s[bp:])
		bp += sz
		ci++
	}
	if !started || byteStart >= byteEnd {
		return ""
	}
	return s[byteStart:byteEnd]
}

// nativePad implements pad_start/pad_end with Unicode character counting (#30).
func nativePad(s string, width int, pad string, atStart bool) string {
	cur := utf8.RuneCountInString(s)
	if cur >= width || pad == "" {
		return s
	}
	need := width - cur
	padLen := utf8.RuneCountInString(pad)
	var b strings.Builder
	written := 0
	for written+padLen <= need {
		b.WriteString(pad)
		written += padLen
	}
	if written < need {
		b.WriteString(utf8Substr(pad, 0, int64(need-written)))
	}
	filler := b.String()
	if atStart {
		return filler + s
	}
	return s + filler
}

// nativeLess is the total order used by sort(): numbers compare numerically,
// everything else by its string form. Deterministic and identical to the C VM.
func nativeLess(a, b Value) bool {
	an := a.k == kInt || a.k == kFloat
	bn := b.k == kInt || b.k == kFloat
	if an && bn {
		return a.asFloat() < b.asFloat()
	}
	return a.String() < b.String()
}

func (v Value) String() string {
	switch v.k {
	case kInt:
		return strconv.FormatInt(v.i, 10)
	case kFloat:
		return strconv.FormatFloat(v.f, 'g', -1, 64)
	case kBool:
		if v.b {
			return "true"
		}
		return "false"
	case kStr:
		return v.s
	case kArray:
		parts := make([]string, len(*v.arr))
		for i, e := range *v.arr {
			parts[i] = e.String()
		}
		return "[" + join(parts, ", ") + "]"
	case kMap:
		ks := mapKeysSorted(v.m)
		parts := make([]string, len(ks))
		for i, k := range ks {
			parts[i] = keyToValue(k).String() + ": " + v.m[k].String()
		}
		return "{" + join(parts, ", ") + "}"
	case kFunc:
		return "<fn#" + strconv.FormatInt(v.i, 10) + ">"
	case kFuture:
		return "<future#" + strconv.FormatInt(v.i, 10) + ">"
	default:
		return "null"
	}
}

func join(parts []string, sep string) string {
	out := ""
	for i, p := range parts {
		if i > 0 {
			out += sep
		}
		out += p
	}
	return out
}

// sorted map keys (deterministic output)
func mapKeysSorted(m map[any]Value) []any {
	ks := make([]any, 0, len(m))
	for k := range m {
		ks = append(ks, k)
	}
	sort.Slice(ks, func(i, j int) bool {
		return keyToValue(ks[i]).String() < keyToValue(ks[j]).String()
	})
	return ks
}

type Func struct {
	name    string
	entry   uint32
	nparams int
	nlocals int
}

type dbgEntry struct {
	pc   int
	line int
}

type Program struct {
	consts  []Value
	funcs   []Func
	entryFn int
	code    []byte
	dbg     []dbgEntry // pc -> line (ordered by pc); empty if no debug
}

type frame struct {
	retpc  int
	locals []Value
	fn     int // function index (for stack trace)
	// localsBase mirrors the C Frame's `locals_base`: this frame's offset
	// into the single `locals_stack[65536]` the C VM carves every frame's
	// locals out of. Go allocates each frame's locals on the heap and so
	// cannot overflow that array — but it must still ABORT WHERE C DOES, or
	// the two engines disagree about which programs are runnable. Kept in the
	// frame rather than as a running counter so unwinding needs no bookkeeping:
	// it is always re-derived from the frame below (see nextLocalsBase).
	localsBase int
}

// exception handler (try/catch). Per-task: an unwind must not cross into
// another task's stack, so 12.5 moved this out of run()'s locals.
type handler struct {
	catchPC int
	sp      int // operand stack depth upon entering try
	fp      int // frame stack depth
	slot    int // catch variable slot (noSlot = none)
}

// ── 12.5: tasks ─────────────────────────────────────────────
//
// A task is one independent execution context: its own operand stack, call
// frames, pc and handlers. Globals and the heap are SHARED, exactly as
// goroutines share them on the go backend.
//
// Scheduling is cooperative and single-threaded, which is a deliberate choice
// rather than a step towards OS threads. Two properties fall out of it that
// preemption would cost:
//
//   * the output is DETERMINISTIC — tasks run in spawn order and switch only
//     at defined points, so a program prints the same thing every run. A VM
//     whose output depends on the host scheduler cannot be compared against
//     the other backends at all, which is what invariant 1 needs.
//   * no locking — since no two tasks are ever mid-instruction at once, a
//     shared array or map cannot tear, and the interpreter loop pays nothing
//     for concurrency it is not using.
//
// What it does NOT buy: CPU parallelism. Two compute-bound tasks take as long
// as running them one after the other. The win is on WAITING — see sleep.
type task struct {
	id         int
	stack      []Value
	sp         int
	localsPool []Value
	frames     []frame
	pc         int
	handlers   []handler

	done   bool
	result Value

	// parked until wakeAt (sleep), or waiting for `awaiting` to finish.
	wakeAt   time.Time
	sleeping bool
	awaiting int // -1 = not waiting on a task
}

// ── debug state (for stack traces in fatal) ────────
var (
	dbgLines  []dbgEntry
	dbgFuncs  []Func
	dbgFrames *[]frame
	dbgPC     *int
)

// lineAt: largest entry with pc <= target (binary search).
func lineAt(pc int) int {
	lo, hi, ans := 0, len(dbgLines)-1, 0
	for lo <= hi {
		mid := (lo + hi) / 2
		if dbgLines[mid].pc <= pc {
			ans = dbgLines[mid].line
			lo = mid + 1
		} else {
			hi = mid - 1
		}
	}
	return ans
}

// stackTrace: active call stack with function name and line.
func stackTrace() string {
	if len(dbgLines) == 0 || dbgFrames == nil || dbgPC == nil {
		return ""
	}
	fr := *dbgFrames
	var b strings.Builder
	b.WriteString("  stack trace (most recent first):\n")
	for i := len(fr) - 1; i >= 0; i-- {
		// where this frame is paused: the top is at the current pc; the
		// others, at the return address of the frame they called.
		var at int
		if i == len(fr)-1 {
			at = *dbgPC
		} else {
			at = fr[i+1].retpc
		}
		name := "?"
		if fr[i].fn >= 0 && fr[i].fn < len(dbgFuncs) {
			name = dbgFuncs[fr[i].fn].name
		}
		fmt.Fprintf(&b, "    at %s (line %d)\n", name, lineAt(at))
	}
	return strings.TrimRight(b.String(), "\n")
}

type childExit struct{ code int64 }
type threadPanic struct{ msg string }

var (
	childDepth      int
	outWriter       io.Writer = os.Stdout
	outMu           sync.Mutex
	activeOSThreads atomic.Int64
	childErrBuf     *strings.Builder
)

// ── Phase 19: Real OS Multi-Threading, Channels, Mutexes & Atomics ──

type vmThread struct {
	done   chan struct{}
	result Value
	errMsg string
}

type vmChan struct {
	ch     chan Value
	mu     sync.Mutex
	closed bool
}

type vmSurface struct {
	w    int
	h    int
	pix  []uint32
	zbuf []float32
}

type workerScratch struct {
	stack  []Value
	locals []Value
	frames []frame
}

var (
	vmNextHandle atomic.Int64
	vmSyncMu     sync.RWMutex
	vmThreads    = map[int64]*vmThread{}
	vmChans      = map[int64]*vmChan{}
	vmMutexes    = map[int64]*sync.Mutex{}
	vmAtomics    = map[int64]*atomic.Int64{}
	vmFBufs      = map[int64][]float64{}
	vmSurfs      = map[int64]*vmSurface{}
	vmWorkerPool = sync.Pool{
		New: func() any {
			return &workerScratch{
				stack:  make([]Value, stackInit),
				locals: make([]Value, localsInit),
				frames: make([]frame, 1, 64),
			}
		},
	}
)

func cloneValue(v Value) Value {
	switch v.k {
	case kArray:
		if v.arr == nil {
			return vArr([]Value{})
		}
		src := *v.arr
		dst := make([]Value, len(src))
		for i, e := range src {
			dst[i] = cloneValue(e)
		}
		return vArr(dst)
	case kMap:
		dst := make(map[any]Value, len(v.m))
		for k, e := range v.m {
			dst[k] = cloneValue(e)
		}
		return vMap(dst)
	case kFunc:
		if v.arr == nil {
			return v
		}
		src := *v.arr
		dst := make([]Value, len(src))
		for i, e := range src {
			dst[i] = cloneValue(e)
		}
		return vClosure(v.i, dst)
	default:
		return v
	}
}

func spawnOSThread(p *Program, fnVal Value, parentGlobals []Value) int64 {
	if activeOSThreads.Load() >= maxThreadsLimit {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: maximum concurrent threads (%d) exceeded", maxThreadsLimit))
	}
	if fnVal.k != kFunc {
		fatal("thread_spawn() requires a function or closure")
	}
	fi := int(fnVal.i)
	if fi < 0 || fi >= len(p.funcs) {
		fatal("thread_spawn(): invalid function index")
	}
	var initArgs []Value
	if fnVal.arr != nil && len(*fnVal.arr) > 0 {
		src := *fnVal.arr
		initArgs = make([]Value, len(src))
		for i, e := range src {
			initArgs[i] = cloneValue(e)
		}
	}
	var clonedGlobals []Value
	if len(parentGlobals) > 0 {
		clonedGlobals = make([]Value, len(parentGlobals))
		for i, g := range parentGlobals {
			clonedGlobals[i] = cloneValue(g)
		}
	}
	id := vmNextHandle.Add(1)
	th := &vmThread{done: make(chan struct{})}
	vmSyncMu.Lock()
	vmThreads[id] = th
	vmSyncMu.Unlock()

	activeOSThreads.Add(1)
	go func() {
		defer func() {
			if r := recover(); r != nil {
				if tp, ok := r.(threadPanic); ok {
					th.errMsg = tp.msg
				} else {
					th.errMsg = fmt.Sprintf("thread panic: %v", r)
				}
			}
			activeOSThreads.Add(-1)
			close(th.done)
		}()
		res := runEntryImpl(p, fi, initArgs, clonedGlobals, true)
		th.result = cloneValue(res)
	}()
	return id
}

func joinOSThread(id int64) (Value, string) {
	vmSyncMu.RLock()
	th, ok := vmThreads[id]
	vmSyncMu.RUnlock()
	if !ok {
		return vNull(), fmt.Sprintf("[Cryo Concurrency] invalid thread handle %d", id)
	}
	<-th.done
	// Keep recently joined handles idempotent; prune ancient completed entries
	// only when a long-running game loop exceeds 4096 live/completed handles.
	vmSyncMu.RLock()
	tooMany := len(vmThreads) > 4096
	vmSyncMu.RUnlock()
	if tooMany {
		vmSyncMu.Lock()
		cutoff := id - 1024
		for k, v := range vmThreads {
			if k < cutoff {
				select {
				case <-v.done:
					delete(vmThreads, k)
				default:
				}
			}
		}
		vmSyncMu.Unlock()
	}
	if th.errMsg != "" {
		return vNull(), th.errMsg
	}
	return cloneValue(th.result), ""
}

func chanNew(cap int64) int64 {
	if cap < 0 {
		cap = 0
	}
	if cap > maxChanCap {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: channel capacity %d exceeds limit (%d)", cap, maxChanCap))
	}
	vmSyncMu.RLock()
	tooMany := len(vmChans) >= maxChanHandles
	vmSyncMu.RUnlock()
	if tooMany {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: maximum channels (%d) exceeded", maxChanHandles))
	}
	id := vmNextHandle.Add(1)
	vmSyncMu.Lock()
	vmChans[id] = &vmChan{ch: make(chan Value, int(cap))}
	vmSyncMu.Unlock()
	return id
}

func chanSend(id int64, val Value) (sent bool) {
	vmSyncMu.RLock()
	c, ok := vmChans[id]
	vmSyncMu.RUnlock()
	if !ok {
		return false
	}
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return false
	}
	c.mu.Unlock()
	defer func() {
		if recover() != nil {
			sent = false
		}
	}()
	c.ch <- cloneValue(val)
	return true
}

func chanRecv(id int64) Value {
	vmSyncMu.RLock()
	c, ok := vmChans[id]
	vmSyncMu.RUnlock()
	if !ok {
		return vNull()
	}
	v, open := <-c.ch
	if !open {
		return vNull()
	}
	return cloneValue(v)
}

func chanTryRecv(id int64) Value {
	vmSyncMu.RLock()
	c, ok := vmChans[id]
	vmSyncMu.RUnlock()
	if !ok {
		return vMap(map[any]Value{"ok": vBool(false), "value": vNull(), "closed": vBool(true)})
	}
	select {
	case v, open := <-c.ch:
		if !open {
			return vMap(map[any]Value{"ok": vBool(false), "value": vNull(), "closed": vBool(true)})
		}
		return vMap(map[any]Value{"ok": vBool(true), "value": cloneValue(v), "closed": vBool(false)})
	default:
		return vMap(map[any]Value{"ok": vBool(false), "value": vNull(), "closed": vBool(false)})
	}
}

func chanClose(id int64) {
	vmSyncMu.RLock()
	c, ok := vmChans[id]
	vmSyncMu.RUnlock()
	if !ok {
		return
	}
	c.mu.Lock()
	if !c.closed {
		c.closed = true
		close(c.ch)
	}
	c.mu.Unlock()
}

func mutexNew() int64 {
	id := vmNextHandle.Add(1)
	vmSyncMu.Lock()
	vmMutexes[id] = &sync.Mutex{}
	vmSyncMu.Unlock()
	return id
}

func mutexLock(id int64) {
	vmSyncMu.RLock()
	m, ok := vmMutexes[id]
	vmSyncMu.RUnlock()
	if ok {
		m.Lock()
	}
}

func mutexUnlock(id int64) {
	vmSyncMu.RLock()
	m, ok := vmMutexes[id]
	vmSyncMu.RUnlock()
	if ok {
		m.Unlock()
	}
}

func atomicNew(init int64) int64 {
	id := vmNextHandle.Add(1)
	a := &atomic.Int64{}
	a.Store(init)
	vmSyncMu.Lock()
	vmAtomics[id] = a
	vmSyncMu.Unlock()
	return id
}

func atomicLoad(id int64) int64 {
	vmSyncMu.RLock()
	a, ok := vmAtomics[id]
	vmSyncMu.RUnlock()
	if !ok {
		return 0
	}
	return a.Load()
}

func atomicStore(id, val int64) {
	vmSyncMu.RLock()
	a, ok := vmAtomics[id]
	vmSyncMu.RUnlock()
	if ok {
		a.Store(val)
	}
}

func atomicAdd(id, delta int64) int64 {
	vmSyncMu.RLock()
	a, ok := vmAtomics[id]
	vmSyncMu.RUnlock()
	if !ok {
		return 0
	}
	return a.Add(delta)
}

func atomicCAS(id, oldVal, newVal int64) bool {
	vmSyncMu.RLock()
	a, ok := vmAtomics[id]
	vmSyncMu.RUnlock()
	if !ok {
		return false
	}
	return a.CompareAndSwap(oldVal, newVal)
}

// ── Phase 21: Zero-Copy Shared Typed Float Buffers & Native Graphics Surfaces ──

func fbufNew(n int64) int64 {
	if n < 0 {
		n = 0
	}
	if n > maxFBufElems {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: fbuf_new(%d) exceeds max elements (%d)", n, maxFBufElems))
	}
	vmSyncMu.RLock()
	tooMany := len(vmFBufs) >= maxFBufHandles
	vmSyncMu.RUnlock()
	if tooMany {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: maximum fbuf handles (%d) exceeded", maxFBufHandles))
	}
	id := vmNextHandle.Add(1)
	buf := make([]float64, int(n))
	vmSyncMu.Lock()
	vmFBufs[id] = buf
	vmSyncMu.Unlock()
	return id
}

func fbufGet(id, idx int64) float64 {
	vmSyncMu.RLock()
	buf, ok := vmFBufs[id]
	vmSyncMu.RUnlock()
	if !ok || idx < 0 || int(idx) >= len(buf) {
		return 0.0
	}
	return buf[idx]
}

func fbufSet(id, idx int64, val float64) {
	vmSyncMu.RLock()
	buf, ok := vmFBufs[id]
	vmSyncMu.RUnlock()
	if !ok || idx < 0 || int(idx) >= len(buf) {
		return
	}
	buf[idx] = val
}

func fbufLen(id int64) int64 {
	vmSyncMu.RLock()
	buf, ok := vmFBufs[id]
	vmSyncMu.RUnlock()
	if !ok {
		return 0
	}
	return int64(len(buf))
}

func fbufFree(id int64) {
	vmSyncMu.Lock()
	delete(vmFBufs, id)
	vmSyncMu.Unlock()
}

func blendARGB(dst, src uint32) uint32 {
	sa := (src >> 24) & 0xFF
	if sa == 255 {
		return src
	}
	if sa == 0 {
		return dst
	}
	inv := 255 - sa
	sr, sg, sb := (src>>16)&0xFF, (src>>8)&0xFF, src&0xFF
	dr, dg, db := (dst>>16)&0xFF, (dst>>8)&0xFF, dst&0xFF
	da := (dst >> 24) & 0xFF
	or := (sr*sa + dr*inv + 127) / 255
	og := (sg*sa + dg*inv + 127) / 255
	ob := (sb*sa + db*inv + 127) / 255
	oa := sa + (da*inv+127)/255
	if oa > 255 {
		oa = 255
	}
	return (oa << 24) | (or << 16) | (og << 8) | ob
}

func surfNew(w, h int64) int64 {
	if w < 1 {
		w = 1
	}
	if h < 1 {
		h = 1
	}
	if w > maxSurfDim || h > maxSurfDim || w*h > maxSurfPixels {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: surf_new(%d, %d) exceeds safe limit (%dx%d / %d px)", w, h, maxSurfDim, maxSurfDim, maxSurfPixels))
	}
	vmSyncMu.RLock()
	tooMany := len(vmSurfs) >= maxSurfHandles
	vmSyncMu.RUnlock()
	if tooMany {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: maximum surface handles (%d) exceeded", maxSurfHandles))
	}
	n := int(w * h)
	z := make([]float32, n)
	inf := float32(math.Inf(1))
	for i := range z {
		z[i] = inf
	}
	s := &vmSurface{
		w:    int(w),
		h:    int(h),
		pix:  make([]uint32, n),
		zbuf: z,
	}
	id := vmNextHandle.Add(1)
	vmSyncMu.Lock()
	vmSurfs[id] = s
	vmSyncMu.Unlock()
	return id
}

func surfLookup(id int64) *vmSurface {
	vmSyncMu.RLock()
	s := vmSurfs[id]
	vmSyncMu.RUnlock()
	return s
}

func surfClear(id int64, col uint32) {
	s := surfLookup(id)
	if s == nil {
		return
	}
	pix := s.pix
	for i := range pix {
		pix[i] = col
	}
	z := s.zbuf
	inf := float32(math.Inf(1))
	for i := range z {
		z[i] = inf
	}
}

func surfSet(id, x, y int64, col uint32) {
	s := surfLookup(id)
	if s == nil || x < 0 || y < 0 || int(x) >= s.w || int(y) >= s.h {
		return
	}
	idx := int(y)*s.w + int(x)
	s.pix[idx] = blendARGB(s.pix[idx], col)
}

func surfGet(id, x, y int64) int64 {
	s := surfLookup(id)
	if s == nil || x < 0 || y < 0 || int(x) >= s.w || int(y) >= s.h {
		return 0
	}
	return int64(s.pix[int(y)*s.w+int(x)])
}

func surfRect(id, x, y, rw, rh int64, col uint32) {
	s := surfLookup(id)
	if s == nil || rw <= 0 || rh <= 0 {
		return
	}
	x0, y0 := int(x), int(y)
	x1, y1 := x0+int(rw), y0+int(rh)
	if x0 < 0 {
		x0 = 0
	}
	if y0 < 0 {
		y0 = 0
	}
	if x1 > s.w {
		x1 = s.w
	}
	if y1 > s.h {
		y1 = s.h
	}
	if x0 >= x1 || y0 >= y1 {
		return
	}
	sa := (col >> 24) & 0xFF
	if sa == 0 {
		return
	}
	pix := s.pix
	w := s.w
	if sa == 255 {
		for py := y0; py < y1; py++ {
			row := pix[py*w+x0 : py*w+x1]
			for i := range row {
				row[i] = col
			}
		}
	} else {
		for py := y0; py < y1; py++ {
			base := py * w
			for px := x0; px < x1; px++ {
				pix[base+px] = blendARGB(pix[base+px], col)
			}
		}
	}
}

func surfLine(id, x0, y0, x1, y1 int64, col uint32) {
	s := surfLookup(id)
	if s == nil {
		return
	}
	dx := x1 - x0
	if dx < 0 {
		dx = -dx
	}
	dy := y1 - y0
	if dy < 0 {
		dy = -dy
	}
	sx := int64(1)
	if x0 > x1 {
		sx = -1
	}
	sy := int64(1)
	if y0 > y1 {
		sy = -1
	}
	err := dx - dy
	x, y := x0, y0
	for {
		if x >= 0 && y >= 0 && int(x) < s.w && int(y) < s.h {
			idx := int(y)*s.w + int(x)
			s.pix[idx] = blendARGB(s.pix[idx], col)
		}
		if x == x1 && y == y1 {
			break
		}
		e2 := err * 2
		if e2 > -dy {
			err -= dy
			x += sx
		}
		if e2 < dx {
			err += dx
			y += sy
		}
	}
}

func surfCircle(id, cx, cy, r int64, col uint32) {
	s := surfLookup(id)
	if s == nil || r < 0 {
		return
	}
	sa := (col >> 24) & 0xFF
	if sa == 0 {
		return
	}
	y0 := int(cy - r)
	y1 := int(cy + r)
	if y0 < 0 {
		y0 = 0
	}
	if y1 >= s.h {
		y1 = s.h - 1
	}
	r2 := r * r
	pix := s.pix
	w := s.w
	for py := y0; py <= y1; py++ {
		dy := int64(py) - cy
		rem := r2 - dy*dy
		if rem < 0 {
			continue
		}
		span := int(math.Sqrt(float64(rem)))
		x0 := int(cx) - span
		x1 := int(cx) + span
		if x0 < 0 {
			x0 = 0
		}
		if x1 >= w {
			x1 = w - 1
		}
		base := py * w
		if sa == 255 {
			for px := x0; px <= x1; px++ {
				pix[base+px] = col
			}
		} else {
			for px := x0; px <= x1; px++ {
				pix[base+px] = blendARGB(pix[base+px], col)
			}
		}
	}
}

func surfTri(id int64, coords Value, col uint32) {
	s := surfLookup(id)
	if s == nil || coords.k != kArray || coords.arr == nil {
		return
	}
	arr := *coords.arr
	if len(arr) < 6 {
		return
	}
	sa := (col >> 24) & 0xFF
	if sa == 0 {
		return
	}
	useZ := len(arr) >= 9
	var x0, y0, z0, x1, y1, z1, x2, y2, z2 float64
	if useZ {
		x0, y0, z0 = arr[0].asFloat(), arr[1].asFloat(), arr[2].asFloat()
		x1, y1, z1 = arr[3].asFloat(), arr[4].asFloat(), arr[5].asFloat()
		x2, y2, z2 = arr[6].asFloat(), arr[7].asFloat(), arr[8].asFloat()
	} else {
		x0, y0 = arr[0].asFloat(), arr[1].asFloat()
		x1, y1 = arr[2].asFloat(), arr[3].asFloat()
		x2, y2 = arr[4].asFloat(), arr[5].asFloat()
	}
	area := (x1-x0)*(y2-y0) - (y1-y0)*(x2-x0)
	if area == 0 {
		return
	}
	// Ensure consistent winding for edge function sign
	if area < 0 {
		x1, x2 = x2, x1
		y1, y2 = y2, y1
		z1, z2 = z2, z1
		area = -area
	}
	invArea := 1.0 / area
	minX := int(math.Floor(math.Min(x0, math.Min(x1, x2))))
	maxX := int(math.Ceil(math.Max(x0, math.Max(x1, x2))))
	minY := int(math.Floor(math.Min(y0, math.Min(y1, y2))))
	maxY := int(math.Ceil(math.Max(y0, math.Max(y1, y2))))
	if minX < 0 {
		minX = 0
	}
	if minY < 0 {
		minY = 0
	}
	if maxX >= s.w {
		maxX = s.w - 1
	}
	if maxY >= s.h {
		maxY = s.h - 1
	}
	pix := s.pix
	zbuf := s.zbuf
	w := s.w
	for py := minY; py <= maxY; py++ {
		fy := float64(py) + 0.5
		base := py * w
		for px := minX; px <= maxX; px++ {
			fx := float64(px) + 0.5
			w0 := (x2-x1)*(fy-y1) - (y2-y1)*(fx-x1)
			w1 := (x0-x2)*(fy-y2) - (y0-y2)*(fx-x2)
			w2 := (x1-x0)*(fy-y0) - (y1-y0)*(fx-x0)
			if w0 >= 0 && w1 >= 0 && w2 >= 0 {
				idx := base + px
				if useZ {
					z := float32((w0*z0 + w1*z1 + w2*z2) * invArea)
					if z >= zbuf[idx] {
						continue
					}
					zbuf[idx] = z
				}
				pix[idx] = blendARGB(pix[idx], col)
			}
		}
	}
}

func surfBlit(dstID, srcID, dx, dy int64) {
	dst := surfLookup(dstID)
	src := surfLookup(srcID)
	if dst == nil || src == nil {
		return
	}
	sx0, sy0 := 0, 0
	dx0, dy0 := int(dx), int(dy)
	cw, ch := src.w, src.h
	if dx0 < 0 {
		sx0 = -dx0
		cw += dx0
		dx0 = 0
	}
	if dy0 < 0 {
		sy0 = -dy0
		ch += dy0
		dy0 = 0
	}
	if dx0+cw > dst.w {
		cw = dst.w - dx0
	}
	if dy0+ch > dst.h {
		ch = dst.h - dy0
	}
	if cw <= 0 || ch <= 0 {
		return
	}
	for row := 0; row < ch; row++ {
		sBase := (sy0+row)*src.w + sx0
		dBase := (dy0+row)*dst.w + dx0
		for col := 0; col < cw; col++ {
			c := src.pix[sBase+col]
			if (c >> 24) == 0 {
				continue
			}
			dst.pix[dBase+col] = blendARGB(dst.pix[dBase+col], c)
		}
	}
}

func surfSaveBMP(id int64, path string) bool {
	capFS(false, path, "surf_save_bmp()")
	s := surfLookup(id)
	if s == nil {
		return false
	}
	w, h := s.w, s.h
	rowStride := (w*3 + 3) &^ 3
	imgSize := rowStride * h
	fileSize := 54 + imgSize
	buf := make([]byte, fileSize)
	buf[0], buf[1] = 'B', 'M'
	binary.LittleEndian.PutUint32(buf[2:6], uint32(fileSize))
	binary.LittleEndian.PutUint32(buf[10:14], 54)
	binary.LittleEndian.PutUint32(buf[14:18], 40)
	binary.LittleEndian.PutUint32(buf[18:22], uint32(w))
	binary.LittleEndian.PutUint32(buf[22:26], uint32(h))
	binary.LittleEndian.PutUint16(buf[26:28], 1)
	binary.LittleEndian.PutUint16(buf[28:30], 24)
	binary.LittleEndian.PutUint32(buf[34:38], uint32(imgSize))
	pix := s.pix
	for y := 0; y < h; y++ {
		srcRow := (h - 1 - y) * w
		dstOff := 54 + y*rowStride
		for x := 0; x < w; x++ {
			c := pix[srcRow+x]
			buf[dstOff+x*3+0] = byte(c & 0xFF)
			buf[dstOff+x*3+1] = byte((c >> 8) & 0xFF)
			buf[dstOff+x*3+2] = byte((c >> 16) & 0xFF)
		}
	}
	return os.WriteFile(path, buf, 0644) == nil
}

func surfFree(id int64) {
	vmSyncMu.Lock()
	delete(vmSurfs, id)
	vmSyncMu.Unlock()
}

func fatal(msg string) {
	if childDepth > 0 {
		if childErrBuf != nil {
			childErrBuf.WriteString(msg)
		} else {
			fmt.Fprintln(os.Stderr, "[Pyro VM] "+msg)
			if tr := stackTrace(); tr != "" {
				fmt.Fprintln(os.Stderr, tr)
			}
		}
		panic(childExit{code: 1})
	}
	if cpuStop != nil {
		cpuStop()
		cpuStop = nil
	}
	fmt.Fprintln(os.Stderr, "[Pyro VM] "+msg)
	if tr := stackTrace(); tr != "" {
		fmt.Fprintln(os.Stderr, tr)
	}
	os.Exit(1)
}

func makeCaptureResult(ok bool, exitCode int64, stdout, errMsg string, durMs int64, includeResult bool, res Value) Value {
	m := map[any]Value{
		"ok":          vBool(ok),
		"exit_code":   vInt(exitCode),
		"stdout":      vStr(stdout),
		"error":       vStr(errMsg),
		"duration_ms": vInt(durMs),
	}
	if includeResult {
		m["result"] = res
	}
	return vMap(m)
}

func runChildCaptured(path string, childArgs []string, forceSandbox bool) Value {
	t0 := time.Now()
	data, err := os.ReadFile(path)
	if err != nil {
		return makeCaptureResult(false, 1, "", "could not read: "+err.Error(), time.Since(t0).Milliseconds(), false, vNull())
	}
	savedArgs := progArgs
	savedAssets := assets
	savedDbgLines := dbgLines
	savedDbgFuncs := dbgFuncs
	savedDbgFrames := dbgFrames
	savedDbgPC := dbgPC
	savedArtifact := artifact
	savedSandboxed := sandboxed
	savedDbgOn := dbgOn
	savedOut := outWriter
	savedErrBuf := childErrBuf

	var outBuf bytes.Buffer
	var errBuf strings.Builder
	ok := true
	var exitCode int64 = 0

	childDepth++
	func() {
		defer func() {
			childDepth--
			dropChildHandles()
			progArgs = savedArgs
			assets = savedAssets
			dbgLines = savedDbgLines
			dbgFuncs = savedDbgFuncs
			dbgFrames = savedDbgFrames
			dbgPC = savedDbgPC
			artifact = savedArtifact
			sandboxed = savedSandboxed
			dbgOn = savedDbgOn
			outWriter = savedOut
			childErrBuf = savedErrBuf
			if r := recover(); r != nil {
				if ce, isCE := r.(childExit); isCE {
					ok = false
					exitCode = ce.code
				} else {
					panic(r)
				}
			}
		}()

		progArgs = childArgs
		assets = map[string]string{}
		artifact = capPolicy{}
		sandboxed = savedSandboxed || forceSandbox
		dbgOn = false
		outWriter = &outBuf
		childErrBuf = &errBuf
		childProg := load(data)
		runEntry(childProg, childProg.entryFn, nil)
	}()

	return makeCaptureResult(ok, exitCode, outBuf.String(), errBuf.String(), time.Since(t0).Milliseconds(), false, vNull())
}

func callChildCaptured(path string, fnName string, fnArgs []Value, forceSandbox bool) Value {
	t0 := time.Now()
	data, err := os.ReadFile(path)
	if err != nil {
		return makeCaptureResult(false, 1, "", "could not read: "+err.Error(), time.Since(t0).Milliseconds(), true, vNull())
	}
	savedArgs := progArgs
	savedAssets := assets
	savedDbgLines := dbgLines
	savedDbgFuncs := dbgFuncs
	savedDbgFrames := dbgFrames
	savedDbgPC := dbgPC
	savedArtifact := artifact
	savedSandboxed := sandboxed
	savedDbgOn := dbgOn
	savedOut := outWriter
	savedErrBuf := childErrBuf

	var outBuf bytes.Buffer
	var errBuf strings.Builder
	ok := true
	var exitCode int64 = 0
	res := vNull()

	childDepth++
	func() {
		defer func() {
			childDepth--
			dropChildHandles()
			progArgs = savedArgs
			assets = savedAssets
			dbgLines = savedDbgLines
			dbgFuncs = savedDbgFuncs
			dbgFrames = savedDbgFrames
			dbgPC = savedDbgPC
			artifact = savedArtifact
			sandboxed = savedSandboxed
			dbgOn = savedDbgOn
			outWriter = savedOut
			childErrBuf = savedErrBuf
			if r := recover(); r != nil {
				if ce, isCE := r.(childExit); isCE {
					ok = false
					exitCode = ce.code
				} else {
					panic(r)
				}
			}
		}()

		progArgs = nil
		assets = map[string]string{}
		artifact = capPolicy{}
		sandboxed = savedSandboxed || forceSandbox
		dbgOn = false
		outWriter = &outBuf
		childErrBuf = &errBuf
		childProg := load(data)

		fnIdx := -1
		for i, f := range childProg.funcs {
			if f.name == fnName {
				fnIdx = i
				break
			}
		}
		if fnIdx < 0 {
			ok = false
			exitCode = 1
			errBuf.WriteString("function '" + fnName + "' not found in " + path)
			return
		}
		fn := childProg.funcs[fnIdx]
		if len(fnArgs) != int(fn.nparams) {
			ok = false
			exitCode = 1
			errBuf.WriteString(fmt.Sprintf("function '%s' expects %d argument(s), got %d", fnName, fn.nparams, len(fnArgs)))
			return
		}
		res = runEntry(childProg, fnIdx, fnArgs)
	}()

	return makeCaptureResult(ok, exitCode, outBuf.String(), errBuf.String(), time.Since(t0).Milliseconds(), true, res)
}

func runPolyglotExec(lang, code, inputJSON string) Value {
	t0 := time.Now()
	l := strings.ToLower(strings.TrimSpace(lang))
	capExec(l, "polyglot_exec()")

	var ext string
	switch l {
	case "python", "py":
		ext = ".py"
	case "node", "js", "javascript":
		ext = ".js"
	case "go":
		ext = ".go"
	case "shell", "sh", "powershell", "bash":
		if runtime.GOOS == "windows" {
			ext = ".ps1"
		} else {
			ext = ".sh"
		}
	default:
		return vMap(map[any]Value{
			"ok":          vBool(false),
			"exit_code":   vInt(1),
			"stdout":      vStr(""),
			"stderr":      vStr("unsupported polyglot language: " + lang + " (supported: python, node, go, shell)"),
			"duration_ms": vInt(time.Since(t0).Milliseconds()),
		})
	}

	tmp, err := os.CreateTemp("", "cryo_pg_*"+ext)
	if err != nil {
		return vMap(map[any]Value{
			"ok":          vBool(false),
			"exit_code":   vInt(1),
			"stdout":      vStr(""),
			"stderr":      vStr("failed to create temp script: " + err.Error()),
			"duration_ms": vInt(time.Since(t0).Milliseconds()),
		})
	}
	tmpPath := tmp.Name()
	_, werr := tmp.WriteString(code)
	cerr := tmp.Close()
	defer os.Remove(tmpPath)
	if werr != nil || cerr != nil {
		return vMap(map[any]Value{
			"ok":          vBool(false),
			"exit_code":   vInt(1),
			"stdout":      vStr(""),
			"stderr":      vStr("failed to write temp script"),
			"duration_ms": vInt(time.Since(t0).Milliseconds()),
		})
	}

	ctx, cancel := context.WithTimeout(context.Background(), polyglotTimeout)
	defer cancel()
	var cmd *exec.Cmd
	switch l {
	case "python", "py":
		pyBin := "python3"
		if runtime.GOOS == "windows" {
			pyBin = "python"
		} else if _, err := exec.LookPath(pyBin); err != nil {
			pyBin = "python"
		}
		cmd = exec.CommandContext(ctx, pyBin, tmpPath)
	case "node", "js", "javascript":
		cmd = exec.CommandContext(ctx, "node", tmpPath)
	case "go":
		cmd = exec.CommandContext(ctx, "go", "run", tmpPath)
	case "shell", "sh", "powershell", "bash":
		if runtime.GOOS == "windows" {
			cmd = exec.CommandContext(ctx, "powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", tmpPath)
		} else {
			cmd = exec.CommandContext(ctx, "sh", tmpPath)
		}
	}

	outBuf := &limitedBuffer{max: maxPolyglotBytes}
	errBuf := &limitedBuffer{max: maxPolyglotBytes}
	cmd.Stdout = outBuf
	cmd.Stderr = errBuf
	cmd.Stdin = strings.NewReader(inputJSON)
	cmd.Env = append(os.Environ(), "CRYO_INPUT="+inputJSON, "PYTHONIOENCODING=utf-8")

	err = cmd.Run()
	var exitCode int64 = 0
	if ctx.Err() == context.DeadlineExceeded {
		exitCode = 124
		errBuf.buf.WriteString("[Cryo Security] ResourceLimit: polyglot_exec() timed out after 30s")
	} else if err != nil {
		if ee, ok := err.(*exec.ExitError); ok {
			exitCode = int64(ee.ExitCode())
		} else {
			exitCode = 1
			if errBuf.buf.Len() == 0 {
				errBuf.buf.WriteString(err.Error())
			}
		}
	}
	return vMap(map[any]Value{
		"ok":          vBool(exitCode == 0),
		"exit_code":   vInt(exitCode),
		"stdout":      vStr(outBuf.buf.String()),
		"stderr":      vStr(errBuf.buf.String()),
		"duration_ms": vInt(time.Since(t0).Milliseconds()),
	})
}

func runChildPyro(path string, childArgs []string) (rc int64) {
	if childDepth >= maxChildDepth {
		fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: maximum nested .pyro depth (%d) exceeded", maxChildDepth))
	}
	data, err := os.ReadFile(path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "[Pyro VM] run_pyro: could not read: "+err.Error())
		return 1
	}
	savedArgs := progArgs
	savedAssets := assets
	savedDbgLines := dbgLines
	savedDbgFuncs := dbgFuncs
	savedDbgFrames := dbgFrames
	savedDbgPC := dbgPC
	savedArtifact := artifact
	savedSandboxed := sandboxed
	savedDbgOn := dbgOn

	childDepth++
	defer func() {
		childDepth--
		dropChildHandles()
		progArgs = savedArgs
		assets = savedAssets
		dbgLines = savedDbgLines
		dbgFuncs = savedDbgFuncs
		dbgFrames = savedDbgFrames
		dbgPC = savedDbgPC
		artifact = savedArtifact
		sandboxed = savedSandboxed
		dbgOn = savedDbgOn
		if r := recover(); r != nil {
			if ce, ok := r.(childExit); ok {
				rc = ce.code
			} else {
				panic(r)
			}
		}
	}()

	progArgs = childArgs
	assets = map[string]string{}
	artifact = capPolicy{}
	dbgOn = false
	childProg := load(data)
	run(childProg)
	return 0
}

// ── loading the .pyro ───────────────────────────────────

func load(data []byte) *Program {
	if len(data) < 6 || string(data[0:4]) != "PYRO" {
		fatal("invalid .pyro file (magic)")
	}
	// v3 widened the string-constant length u16 -> u32; v2 is still accepted.
	ver := data[4]
	if ver != 2 && ver != 3 {
		fatal("unsupported .pyro version (expected v2 or v3)")
	}
	flags := data[5]
	// 11.14 — integrity. Checked BEFORE anything is parsed: everything below
	// reads offsets and lengths out of this buffer, and a tampered container is
	// exactly the input that makes those lie.
	data = verifySignature(data, flags)
	p := &Program{}
	pos := 6
	rd16 := func() int { v := int(binary.LittleEndian.Uint16(data[pos:])); pos += 2; return v }
	rd32 := func() uint32 { v := binary.LittleEndian.Uint32(data[pos:]); pos += 4; return v }

	// Checked before allocating: a corrupt count would otherwise reserve
	// gigabytes, and on Windows that starves the other processes too.
	need := func(n int, what string) {
		if n > len(data)-pos {
			fatal(fmt.Sprintf("malformed .pyro: %s needs %d byte(s) at offset %d, but the file has only %d left",
				what, n, pos, len(data)-pos))
		}
	}

	nconsts := rd16()
	p.consts = make([]Value, nconsts)
	for i := 0; i < nconsts; i++ {
		tag := data[pos]
		pos++
		switch tag {
		case 1:
			p.consts[i] = vInt(int64(binary.LittleEndian.Uint64(data[pos:])))
			pos += 8
		case 2:
			p.consts[i] = vFloat(math.Float64frombits(binary.LittleEndian.Uint64(data[pos:])))
			pos += 8
		case 3:
			// v3 stores the length as u32; v2 as u16.
			n := 0
			if ver >= 3 {
				n = int(rd32())
			} else {
				n = rd16()
			}
			p.consts[i] = vStr(string(data[pos : pos+n]))
			pos += n
		case 4:
			p.consts[i] = vBool(data[pos] != 0)
			pos++
		default:
			fatal("unknown constant tag")
		}
	}
	nfuncs := rd16()
	p.funcs = make([]Func, nfuncs)
	for i := 0; i < nfuncs; i++ {
		nameidx := rd16()
		entry := rd32()
		nparams := int(data[pos])
		pos++
		nlocals := rd16()
		p.funcs[i] = Func{name: p.consts[nameidx].s, entry: entry, nparams: nparams, nlocals: nlocals}
	}
	p.entryFn = rd16()
	codelen := int(rd32())
	need(codelen, "code section")
	code := make([]byte, codelen)
	copy(code, data[pos:pos+codelen])
	pos += codelen
	if flags&0x01 != 0 {
		xorDecode(code)
	}
	p.code = code
	// sandbox policy recorded in the artifact (bit2): the VM refuses
	// network/machine natives. Can also be enabled at runtime
	// via PYRO_SANDBOX=1 (never disables what the artifact required).
	if flags&0x04 != 0 {
		sandboxed = true
	}
	// 11.9 — embedded assets, if present. Read AFTER the debug section, in
	// the same order the generator writes them.
	defer func() {
		if flags&0x08 == 0 {
			return
		}
		n := int(rd32())
		for i := 0; i < n; i++ {
			nl := int(rd32())
			name := string(data[pos : pos+nl])
			pos += nl
			dl := int(rd32())
			assets[name] = string(data[pos : pos+dl])
			pos += dl
		}
	}()

	// 11.12 — permissions the ARTIFACT declares, enforced alongside any
	// operator policy. Read last, after the assets.
	defer func() {
		if flags&0x10 == 0 {
			return
		}
		n := int(rd32())
		spec := string(data[pos : pos+n])
		pos += n
		sandboxed = true
		parsePolicyInto(&artifact, spec)
	}()

	// debug section (pc -> line), if present
	if flags&0x02 != 0 {
		ndbg := int(rd32())
		need(ndbg*8, "debug section") // 2 x u32 each
		p.dbg = make([]dbgEntry, ndbg)
		for i := 0; i < ndbg; i++ {
			pc := int(rd32())
			line := int(rd32())
			p.dbg[i] = dbgEntry{pc: pc, line: line}
		}
	}
	return p
}

// inverse of the generator's rolling XOR (light obfuscation, not strong crypto)
func xorDecode(code []byte) {
	k := byte(0x5A)
	for i := range code {
		b := code[i] ^ k
		code[i] = b
		k = byte((int(k)*31 + 7 + int(b)) & 0xFF)
	}
}

// ── container operations ──────────────────────────────────

func lengthOf(v Value) int64 {
	switch v.k {
	case kStr:
		return int64(utf8.RuneCountInString(v.s))
	case kArray:
		return int64(len(*v.arr))
	case kMap:
		return int64(len(v.m))
	default:
		fatal("len() applied to a value without length")
		return 0
	}
}

func indexGet(cont, key Value) (Value, string) {
	switch cont.k {
	case kArray:
		idx := key.i
		if idx < 0 || idx >= int64(len(*cont.arr)) {
			return vNull(), fmt.Sprintf("[Cryo Security] IndexError: index %d out of bounds (len=%d)", idx, len(*cont.arr))
		}
		return (*cont.arr)[idx], ""
	case kMap:
		if v, ok := cont.m[keyOf(key)]; ok {
			return v, ""
		}
		return vNull(), ""
	case kStr:
		ch, ok := utf8CharAt(cont.s, key.i)
		if !ok {
			return vNull(), "[Cryo Security] IndexError: string index out of bounds"
		}
		return vStr(ch), ""
	default:
		fatal("indexing a non-indexable value")
		return vNull(), ""
	}
}

func indexSet(cont, key, val Value) string {
	switch cont.k {
	case kArray:
		idx := key.i
		if idx < 0 || idx >= int64(len(*cont.arr)) {
			return fmt.Sprintf("[Cryo Security] IndexError: index %d out of bounds", idx)
		}
		(*cont.arr)[idx] = val
		return ""
	case kMap:
		cont.m[keyOf(key)] = val
		return ""
	default:
		fatal("indexed assignment on a non-indexable value")
		return ""
	}
}

// ── execution ────────────────────────────────────────────────

// 13.4 — the operand stack is a slice indexed by an integer `sp`, not a slice
// grown with append.
//
// The profile in BENCHMARKS.md is what chose this. On `arith`, the densest
// opcode mix in the suite, `pop` was 14% flat and `push` 7% while `binOp` — the
// arithmetic the instructions exist to perform — was 7%. A fifth of the VM's
// time was operand-stack bookkeeping: every push an `append` with a capacity
// check and a slice-header write-back, every pop a re-slice, and both behind an
// indirect call through a closure the compiler cannot inline (they are captured
// by save/load, so they and the stack live on the heap).
//
// `stack[sp] = v; sp++` and `sp--; v := stack[sp]` at the use site have none of
// that. The CEILING mirrors the C VM's `static Value stack[65536]`, so the two
// engines overflow at the same depth on the same program — a Go VM that grew
// without limit would accept a program the C VM aborts on, which is invariant 1
// broken in the direction that is hardest to notice, since the engine that
// disagrees is the one that appears to work.
//
// Underflow is caught by Go's own bounds check, exactly as the append version
// caught it: sp-1 on an empty stack indexes out of range and panics.
//
// The stack GROWS rather than being allocated at stackMax up front, and that is
// a measured decision, not caution. Allocating all 65536 slots made `strings`
// — the allocation-heavy benchmark — 10% SLOWER while every other program got
// faster. `Value` contains a string, a slice pointer and a map, so 65536 of
// them is 4 MB the collector must scan on every cycle whether the program uses
// two slots or twenty thousand: GODEBUG=gctrace showed GC going from 4% of
// runtime to 13%. Starting small and doubling keeps the scan proportional to
// what the program actually uses.
//
// One headroom check per instruction pays for it, in the same place and shape
// the C VM has always had it. No instruction pushes more than it pops plus one,
// so 4 slots of headroom is slack; the check is a single unsigned comparison
// against a local, not append's capacity test plus call plus slice-header
// write-back at every push site.
const (
	// Every bounded resource the C VM has, with the C VM's own size. A Go VM
	// that grows where the C VM is fixed ACCEPTS PROGRAMS THE C VM ABORTS ON,
	// which is invariant 1 broken in the direction that is hardest to notice:
	// the engine that disagrees is the one that appears to work. 13.4 applied
	// that reasoning to the value stack and mirrored only that one; the other
	// two were found by 14.1 writing the parity test for runaway recursion and
	// discovering the two engines abort at different depths with different
	// messages — 4095 frames and "call stack overflow" on C, 65531 frames and
	// "value stack overflow" on Go.
	stackMax   = 65536 // mirrors `static Value stack[65536]`        (main.c:61)
	localsMax  = 65536 // mirrors `static Value locals_stack[65536]` (main.c:63)
	frameMax   = 4096  // mirrors `static Frame frames[4096]`   (main.c:57)
	handlerMax = 4096  // mirrors `static Handler handlers[4096]` (main.c:59)
	stackInit  = 256
	localsInit = 512
)

// checkFrames / checkHandlers: the C VM's guards, in the C VM's shape.
//
// `> max-2` rather than `>= max` is not arbitrary — it is main.c:574 and
// main.c:819 exactly, so both engines abort while pushing the SAME call, and
// the stack traces this suite compares byte for byte are the same length.
// Bounded here, not per instruction: these two stacks only move on a call, a
// return and a try (the 11.22 note in main.c says the same).
func checkFrames(n int) {
	if n > frameMax-2 {
		fatal("malformed .pyro: call stack overflow (runaway recursion?)")
	}
}

func checkHandlers(n int) {
	if n > handlerMax-2 {
		fatal("malformed .pyro: exception handler stack overflow")
	}
}

// nextLocalsBase: where the next frame's locals would start in the C VM's
// `locals_stack`. Derived from the top frame, so it is correct after a return
// or an exception unwind without either path having to adjust a counter.
func nextLocalsBase(frames []frame) int {
	if len(frames) == 0 {
		return 0
	}
	top := frames[len(frames)-1]
	return top.localsBase + len(top.locals)
}

// checkLocals: the C VM writes `locals_stack[next_base + i]` for every local of
// the callee (main.c:565, main.c:616) and bounded NONE of it — with frames now
// capped at 4095, a function with 17 locals recursing to ~3900 puts next_base
// past 65536 and the C VM writes off the end of a static array. That is memory
// corruption from a VALID program, not from malformed bytecode.
//
// Checked BEFORE the frame guard because that is the order the C VM's writes
// happen in: it fills the locals and only then tests `fp`, so when a deep
// recursion would trip both, the locals limit is the one that reports.
func checkLocals(base, nlocals int) {
	if base+nlocals > localsMax-2 {
		fatal("malformed .pyro: locals stack overflow (runaway recursion?)")
	}
}

// growStack: out of line, because it runs once per doubling and inlining it
// into the dispatch loop would cost code size on the path that never takes it.
func growStack(s []Value) []Value {
	n := len(s) * 2
	if n > stackMax {
		n = stackMax
	}
	if n == len(s) {
		// Already at the ceiling. The C VM's wording, so a program that
		// overflows reports the same thing on both engines.
		fatal("malformed .pyro: value stack overflow")
	}
	out := make([]Value, n)
	copy(out, s)
	return out
}

func growLocals(s []Value, need int, frames []frame) []Value {
	n := len(s)
	if n == 0 {
		n = localsInit
	}
	for n < need {
		n *= 2
	}
	if n > localsMax {
		n = localsMax
	}
	out := make([]Value, n)
	copy(out, s)
	for i := range frames {
		b := frames[i].localsBase
		frames[i].locals = out[b : b+len(frames[i].locals)]
	}
	return out
}

func run(p *Program) {
	runEntryImpl(p, p.entryFn, nil, nil, false)
}

func runEntry(p *Program, entryFn int, initArgs []Value) Value {
	return runEntryImpl(p, entryFn, initArgs, nil, false)
}

func runEntryImpl(p *Program, entryFn int, initArgs []Value, initGlobals []Value, isWorker bool) Value {
	abort := func(msg string) {
		if isWorker {
			panic(threadPanic{msg: msg})
		}
		fatal(msg)
	}
	code := p.code
	var stack []Value
	var localsPool []Value
	var frames []frame
	if isWorker {
		ws := vmWorkerPool.Get().(*workerScratch)
		stack = ws.stack
		localsPool = ws.locals
		frames = ws.frames[:1]
		defer func() {
			clear(stack)
			clear(localsPool)
			clear(frames)
			ws.stack = stack
			ws.locals = localsPool
			ws.frames = frames[:1]
			vmWorkerPool.Put(ws)
		}()
	} else {
		stack = make([]Value, stackInit)
		localsPool = make([]Value, localsInit)
		frames = make([]frame, 1, 64)
	}
	sp := 0

	main := p.funcs[entryFn]
	checkLocals(0, int(main.nlocals))
	if int(main.nlocals) > len(localsPool) {
		localsPool = growLocals(localsPool, int(main.nlocals), nil)
	}
	frames[0] = frame{retpc: -1, locals: localsPool[0:main.nlocals], fn: entryFn, localsBase: 0}
	curLocals := frames[0].locals
	if len(initArgs) > 0 {
		nCopy := len(initArgs)
		if nCopy > len(curLocals) {
			nCopy = len(curLocals)
		}
		copy(curLocals[:nCopy], initArgs[:nCopy])
	}
	pc := int(main.entry)

	// Roadmap 11.1 — module state, shared by every frame. Grown on demand by
	// opSETGLOBAL so the .pyro container needs no globals count and v3 files
	// keep loading unchanged.
	var globals []Value
	if len(initGlobals) > 0 {
		globals = initGlobals
	}

	// debug state accessible by fatal() (stack trace) — only on main thread
	if !isWorker {
		dbgLines = p.dbg
		dbgFuncs = p.funcs
		dbgFrames = &frames
		dbgPC = &pc
	}

	// exception handlers stack (try/catch) — the running task's
	var handlers []handler

	rd16 := func() int { v := int(binary.LittleEndian.Uint16(code[pc:])); pc += 2; return v }
	rdi32 := func() int { v := int(int32(binary.LittleEndian.Uint32(code[pc:]))); pc += 4; return v }

	// raise: unwinds to the nearest handler; returns false if none.
	raise := func(v Value) bool {
		if len(handlers) == 0 {
			return false
		}
		h := handlers[len(handlers)-1]
		handlers = handlers[:len(handlers)-1]
		if h.sp <= sp {
			sp = h.sp
		}
		frames = frames[:h.fp]
		curLocals = frames[len(frames)-1].locals
		// An exception can unwind several frames at once; without this the
		// profile would keep charging time to a function that already returned.
		profSet(frames[len(frames)-1].fn)
		if h.slot != noSlot {
			curLocals[h.slot] = v
		}
		pc = h.catchPC
		return true
	}

	// ── 12.5 — the scheduler ─────────────────────────
	//
	// run()'s locals (stack/frames/pc/handlers) ARE the running task's working
	// set; save/load swap them. Doing it this way rather than indirecting every
	// access through cur.* keeps the interpreter loop byte-for-byte the code it
	// was before concurrency existed, so a single-task program pays nothing.
	tasks := []*task{{id: 0, awaiting: -1}}
	cur := tasks[0]
	save := func() {
		cur.stack, cur.sp, cur.localsPool, cur.frames, cur.pc, cur.handlers = stack, sp, localsPool, frames, pc, handlers
	}
	load := func() {
		stack, sp, localsPool, frames, pc, handlers = cur.stack, cur.sp, cur.localsPool, cur.frames, cur.pc, cur.handlers
		curLocals = frames[len(frames)-1].locals
		profSet(frames[len(frames)-1].fn)
	}

	ready := func(t *task) bool {
		if t.done {
			return false
		}
		if t.sleeping {
			return !time.Now().Before(t.wakeAt)
		}
		if t.awaiting >= 0 {
			return tasks[t.awaiting].done
		}
		return true
	}

	// pick: round-robin from the task after the current one, so tasks run in
	// spawn order and the schedule does not depend on the host. Returns false
	// when nothing can ever run again.
	pick := func() bool {
		n := len(tasks)
		try := func() bool {
			for off := 1; off <= n; off++ {
				t := tasks[(cur.id+off)%n]
				if ready(t) {
					t.sleeping = false
					cur = t
					return true
				}
			}
			return false
		}
		if try() {
			return true
		}
		// Nothing runnable now. If someone is sleeping, the wait is real work:
		// block until the earliest wake rather than spinning. This is what makes
		// a fan-out of sleeps cost the LONGEST one instead of their sum.
		var earliest time.Time
		for _, t := range tasks {
			if !t.done && t.sleeping && (earliest.IsZero() || t.wakeAt.Before(earliest)) {
				earliest = t.wakeAt
			}
		}
		if !earliest.IsZero() {
			if d := time.Until(earliest); d > 0 {
				time.Sleep(d)
			}
			return try()
		}
		return false
	}

	deadlock := func() {
		// Naming the cycle matters: "deadlock" alone leaves the reader counting
		// awaits by hand. A hang would be worse than either.
		msg := "[Cryo Concurrency] deadlock: no task can make progress"
		for _, t := range tasks {
			if !t.done && t.awaiting >= 0 {
				msg += fmt.Sprintf("\n  task %d is awaiting task %d, which has not finished",
					t.id, t.awaiting)
			}
		}
		fatal(msg)
	}

	profBegin(len(p.funcs))
	profSet(p.entryFn)
	defer profEnd(p.funcs)

	limitsOn := vmMaxSteps > 0 || vmTimeoutMs > 0
	var stepCount int64 = 0

	for {
		if limitsOn {
			stepCount++
			if vmMaxSteps > 0 && stepCount > vmMaxSteps {
				abort(fmt.Sprintf("[Cryo Security] ResourceLimit: instruction budget (%d) exceeded", vmMaxSteps))
			}
			if vmTimeoutMs > 0 && (stepCount&4095) == 0 && time.Now().After(vmDeadline) {
				abort(fmt.Sprintf("[Cryo Security] ResourceLimit: execution timeout (%d ms) exceeded", vmTimeoutMs))
			}
		}
		// 11.25 — the debugger's only per-instruction cost. dbgOn is false in
		// every normal run, and `continue` with no breakpoints set turns it
		// back off, so a debugged program runs at full speed once it is past
		// the part you were looking at.
		if dbgOn {
			if !dbg.before(pc, frames) {
				return vNull()
			}
		}
		// 13.4 — headroom for this instruction's pushes. One unsigned compare
		// against a local; the growth itself is out of line and runs at most
		// log2(stackMax/stackInit) times in a whole program.
		if sp+4 > len(stack) {
			stack = growStack(stack)
		}
		op := code[pc]
		pc++
		switch op {
		case opHALT:
			return vNull()
		case opCONST:
			stack[sp] = p.consts[rd16()]
			sp++
		case opTRUE:
			stack[sp] = vBool(true)
			sp++
		case opFALSE:
			stack[sp] = vBool(false)
			sp++
		case opNULL:
			stack[sp] = vNull()
			sp++
		case opPOP:
			sp--
		case opLOAD:
			stack[sp] = curLocals[rd16()]
			sp++
		case opSTORE:
			slot := rd16()
			sp--
			curLocals[slot] = stack[sp]
		case opGETGLOBAL:
			i := int(rd16())
			if i >= len(globals) {
				// Reading before the initialiser ran. The compiler emits the
				// initialiser first, so this is defensive rather than reachable.
				stack[sp] = Value{k: kNull}
				sp++
			} else {
				stack[sp] = globals[i]
				sp++
			}
		case opSETGLOBAL:
			i := int(rd16())
			// Grown on demand: the container carries no globals count, so v3
			// files keep loading unchanged.
			for len(globals) <= i {
				globals = append(globals, Value{k: kNull})
			}
			sp--
			globals[i] = stack[sp]
		case opADD, opSUB, opMUL, opDIV, opMOD,
			opBAND, opBOR, opBXOR, opSHL, opSHR,
			opEQ, opNE, opLT, opGT, opLE, opGE:
			sp -= 2
			res, errMsg := binOp(op, stack[sp], stack[sp+1])
			if errMsg != "" {
				if !raise(vStr(errMsg)) {
					fatal(errMsg)
				}
				continue
			}
			stack[sp] = res
			sp++
		case opNEG:
			a := stack[sp-1]
			if a.k == kFloat {
				stack[sp-1] = vFloat(-a.f)
			} else {
				if a.i == -1<<63 {
					sp--
					msg := "[Cryo Security] Overflow: integer negation"
					if !raise(vStr(msg)) {
						fatal(msg)
					}
					continue
				}
				stack[sp-1] = vInt(-a.i)
			}
		case opBNOT:
			stack[sp-1] = vInt(^stack[sp-1].i)
		case opNOT:
			stack[sp-1] = vBool(!stack[sp-1].truthy())
		case opJMP:
			rel := rdi32()
			pc += rel
		case opJMPF:
			rel := rdi32()
			sp--
			if !stack[sp].truthy() {
				pc += rel
			}
		case opJMPT:
			rel := rdi32()
			sp--
			if stack[sp].truthy() {
				pc += rel
			}
		case opCALL:
			fi := rd16()
			argc := int(code[pc])
			pc++
			fn := p.funcs[fi]
			nloc := int(fn.nlocals)
			top := &frames[len(frames)-1]
			lbase := top.localsBase + len(top.locals)
			checkLocals(lbase, nloc)
			if lbase+nloc > len(localsPool) {
				localsPool = growLocals(localsPool, lbase+nloc, frames)
			}
			locals := localsPool[lbase : lbase+nloc]
			base := sp - argc
			copy(locals, stack[base:sp])
			if argc < nloc {
				clear(locals[argc:nloc])
			}
			sp = base
			checkFrames(len(frames))
			frames = append(frames, frame{retpc: pc, locals: locals, fn: fi, localsBase: lbase})
			curLocals = locals
			profSet(fi)
			pc = int(fn.entry)
		case opPUSHFN:
			stack[sp] = vFunc(int64(rd16()))
			sp++
		case opCLOSURE:
			fi := int64(rd16())
			ncap := int(code[pc])
			pc++
			base := sp - ncap
			cap := make([]Value, ncap)
			copy(cap, stack[base:sp])
			sp = base
			stack[sp] = vClosure(fi, cap)
			sp++
		case opCALLVALUE:
			argc := int(code[pc])
			pc++
			base := sp - argc
			fnval := stack[base-1]
			if fnval.k != kFunc {
				fatal("call of a non-function value")
			}
			fi := int(fnval.i)
			fn := p.funcs[fi]
			nloc := int(fn.nlocals)
			top := &frames[len(frames)-1]
			lbase := top.localsBase + len(top.locals)
			checkLocals(lbase, nloc)
			if lbase+nloc > len(localsPool) {
				localsPool = growLocals(localsPool, lbase+nloc, frames)
			}
			locals := localsPool[lbase : lbase+nloc]
			// captured values occupy the leading locals, then the arguments
			ncap := 0
			if fnval.arr != nil {
				ncap = len(*fnval.arr)
				copy(locals, *fnval.arr)
			}
			copy(locals[ncap:], stack[base:sp])
			if ncap+argc < nloc {
				clear(locals[ncap+argc : nloc])
			}
			sp = base - 1 // drop the args and the fn value beneath them
			checkFrames(len(frames))
			frames = append(frames, frame{retpc: pc, locals: locals, fn: fi, localsBase: lbase})
			curLocals = locals
			profSet(fi)
			pc = int(fn.entry)
		case opRET:
			sp--
			ret := stack[sp]
			fr := frames[len(frames)-1]
			frames = frames[:len(frames)-1]
			if fr.retpc < 0 {
				if cur.id == 0 {
					// The main task returning ends the program, and any task
					// still in flight is dropped — the same thing that happens
					// to a goroutine when main returns on the go backend.
					return ret
				}
				cur.done = true
				cur.result = ret
				save()
				if !pick() {
					deadlock()
				}
				load()
				break
			}
			curLocals = frames[len(frames)-1].locals
			profSet(frames[len(frames)-1].fn)
			pc = fr.retpc
			stack[sp] = ret
			sp++
		case opPRINT:
			sp--
			if activeOSThreads.Load() > 0 {
				outMu.Lock()
				fmt.Fprintln(outWriter, stack[sp].String())
				outMu.Unlock()
			} else {
				fmt.Fprintln(outWriter, stack[sp].String())
			}
		case opPRINTLN:
			if activeOSThreads.Load() > 0 {
				outMu.Lock()
				fmt.Fprintln(outWriter)
				outMu.Unlock()
			} else {
				fmt.Fprintln(outWriter)
			}
		case opASSERT:
			sp -= 2
			cond := stack[sp+1]
			msg := stack[sp]
			if !cond.truthy() {
				if !raise(vStr("[Cryo Assert] " + msg.String())) {
					abort("[Cryo Assert] " + msg.String())
				}
			}
		case opTRYPUSH:
			rel := rdi32()
			slot := rd16()
			checkHandlers(len(handlers))
			handlers = append(handlers, handler{
				catchPC: pc + rel, sp: sp, fp: len(frames), slot: slot})
		case opTRYPOP:
			if len(handlers) > 0 {
				handlers = handlers[:len(handlers)-1]
			}
		case opTHROW:
			sp--
			v := stack[sp]
			if !raise(v) {
				abort("uncaught exception: " + v.String())
			}
		case opCOALESCE:
			sp -= 2
			if stack[sp].k == kNull {
				stack[sp] = stack[sp+1]
			}
			sp++
		case opUNWRAP:
			if stack[sp-1].k == kNull {
				sp--
				if !raise(vStr("[Cryo Security] unwrap of null value")) {
					fatal("[Cryo Security] unwrap of null value")
				}
			}
		case opNEWARR:
			n := rd16()
			base := sp - n
			elems := make([]Value, n)
			copy(elems, stack[base:sp])
			sp = base
			stack[sp] = vArr(elems)
			sp++
		case opNEWMAP:
			n := rd16()
			base := sp - 2*n
			mm := make(map[any]Value, n)
			for j := 0; j < n; j++ {
				mm[keyOf(stack[base+2*j])] = stack[base+2*j+1]
			}
			sp = base
			stack[sp] = vMap(mm)
			sp++
		case opINDEX:
			sp -= 2
			res, errMsg := indexGet(stack[sp], stack[sp+1])
			if errMsg != "" {
				if !raise(vStr(errMsg)) {
					fatal(errMsg)
				}
				continue
			}
			stack[sp] = res
			sp++
		case opSETIDX:
			sp -= 3
			if errMsg := indexSet(stack[sp], stack[sp+1], stack[sp+2]); errMsg != "" {
				if !raise(vStr(errMsg)) {
					fatal(errMsg)
				}
				continue
			}
		case opLEN:
			stack[sp-1] = vInt(lengthOf(stack[sp-1]))
		case opAPPEND:
			sp -= 2
			arr := stack[sp]
			if arr.k != kArray {
				fatal("push on a non-array value")
			}
			*arr.arr = append(*arr.arr, stack[sp+1])
			stack[sp] = vInt(int64(len(*arr.arr)))
			sp++
		case opHAS:
			sp -= 2
			mp := stack[sp]
			if mp.k != kMap {
				stack[sp] = vBool(false)
			} else {
				_, ok := mp.m[keyOf(stack[sp+1])]
				stack[sp] = vBool(ok)
			}
			sp++
		case opKEYS:
			sp--
			mp := stack[sp]
			if mp.k != kMap {
				fatal("keys() applied to a non-map value")
			}
			ks := mapKeysSorted(mp.m)
			out := make([]Value, len(ks))
			for i, k := range ks {
				out[i] = keyToValue(k)
			}
			stack[sp] = vArr(out)
			sp++
		case opSPAWN:
			sp--
			fnval := stack[sp]
			if fnval.k != kFunc {
				fatal("spawn of a non-function value")
			}
			fi := int(fnval.i)
			fn := p.funcs[fi]
			ntCap := localsInit
			if int(fn.nlocals) > ntCap {
				ntCap = int(fn.nlocals)
			}
			ntPool := make([]Value, ntCap)
			locals := ntPool[0:fn.nlocals]
			if fnval.arr != nil {
				copy(locals, *fnval.arr) // captured values lead the locals
			}
			nt := &task{
				id:         len(tasks),
				stack:      make([]Value, stackInit),
				localsPool: ntPool,
				awaiting:   -1,
				frames:     []frame{{retpc: -1, locals: locals, fn: fi, localsBase: 0}},
				pc:         int(fn.entry),
			}
			tasks = append(tasks, nt)
			// The spawner keeps running: `spawn` fires work off, it does not
			// hand over. The new task runs at the spawner's next yield.
			stack[sp] = vFuture(int64(nt.id))
			sp++
		case opAWAIT:
			sp--
			fv := stack[sp]
			if fv.k != kFuture {
				fatal("await of a non-future value")
			}
			tid := int(fv.i)
			if tid == cur.id {
				fatal("[Cryo Concurrency] a task cannot await itself")
			}
			if tasks[tid].done {
				cur.awaiting = -1
				stack[sp] = tasks[tid].result
				sp++
				break
			}
			// Not ready. Put the future back and rewind to this instruction, so
			// resuming re-executes the await instead of finishing it inside
			// whichever task runs next — the switch below changes the working
			// set out from under this case.
			stack[sp] = fv
			sp++
			pc--
			cur.awaiting = tid
			save()
			if !pick() {
				deadlock()
			}
			load()
		case opNATIVE:
			nid := int(code[pc])
			argc := int(code[pc+1])
			pc += 2
			base := sp - argc
			args := make([]Value, argc)
			copy(args, stack[base:sp])
			sp = base
			// 12.5 — sleep is the yield point, and the only one. A task that
			// waits lets the others run, which is the whole reason to spawn:
			// five tasks sleeping 30ms cost 30ms, not 150ms. With no other
			// task alive it is an ordinary sleep, so a single-threaded program
			// behaves exactly as before.
			if nid == 26 && argc == 1 && len(tasks) > 1 {
				cur.sleeping = true
				cur.wakeAt = time.Now().Add(time.Duration(nativeInt(args[0])) * time.Millisecond)
				stack[sp] = vNull() // sleep's own result, left for the resumed task
				sp++
				save()
				if !pick() {
					deadlock()
				}
				load()
				break
			}
			if nid == 82 && argc == 1 {
				stack[sp] = vInt(spawnOSThread(p, args[0], globals))
				sp++
				break
			}
			if nid == 83 && argc == 1 {
				res, errMsg := joinOSThread(nativeInt(args[0]))
				if errMsg != "" {
					if !raise(vStr(errMsg)) {
						abort(errMsg)
					}
					break
				}
				stack[sp] = res
				sp++
				break
			}
			if nid >= 120 && nid <= 125 {
				res, errMsg := callCryptoNative(nid, args)
				if errMsg != "" {
					if !raise(vStr(errMsg)) {
						abort(errMsg)
					}
					break
				}
				stack[sp] = res
				sp++
				break
			}
			if nid >= 126 && nid <= 135 {
				call := dbNative
				if nid >= 130 {
					call = netNative
				}
				res, errMsg := call(nid, args)
				if errMsg != "" {
					if !raise(vStr(errMsg)) {
						abort(errMsg)
					}
					break
				}
				stack[sp] = res
				sp++
				break
			}
			stack[sp] = native(nid, args)
			sp++
		default:
			fatal(fmt.Sprintf("unknown opcode 0x%02X at pc=%d", op, pc-1))
		}
	}
}

// valueToGo: Pyro Value -> interface{} tree for json.Marshal.
func valueToGo(v Value) interface{} {
	switch v.k {
	case kInt:
		return v.i
	case kFloat:
		return v.f
	case kBool:
		return v.b
	case kStr:
		return v.s
	case kArray:
		out := make([]interface{}, len(*v.arr))
		for i, e := range *v.arr {
			out[i] = valueToGo(e)
		}
		return out
	case kMap:
		out := make(map[string]interface{}, len(v.m))
		for k, val := range v.m {
			out[keyToValue(k).String()] = valueToGo(val)
		}
		return out
	default:
		return nil
	}
}

// goToValue: json.Unmarshal tree -> Pyro Value. JSON integer
// numbers become int64 (Cryo structs usually have int fields); with fractional
// part, become float64.
func goToValue(x interface{}) Value {
	switch t := x.(type) {
	case nil:
		return vNull()
	case bool:
		return vBool(t)
	case json.Number:
		s := string(t)
		if !strings.ContainsAny(s, ".eE") {
			if iv, err := t.Int64(); err == nil {
				return vInt(iv)
			}
		}
		if fv, err := t.Float64(); err == nil {
			return vFloat(fv)
		}
		return vNull()
	case float64:
		if t == math.Trunc(t) && !math.IsInf(t, 0) {
			return vInt(int64(t))
		}
		return vFloat(t)
	case string:
		return vStr(t)
	case []interface{}:
		out := make([]Value, len(t))
		for i, e := range t {
			out[i] = goToValue(e)
		}
		return vArr(out)
	case map[string]interface{}:
		m := make(map[any]Value, len(t))
		for k, val := range t {
			m[any(k)] = goToValue(val)
		}
		return vMap(m)
	default:
		return vNull()
	}
}

// httpGet: simple GET; returns the body, or "" in case of error (like in go).
// A body cut short (timeout mid-read) is a failure too, as in the C VM.
func httpGet(url string) string {
	httpClient.Timeout = httpEnvTimeout("PYRO_HTTP_CLIENT_TIMEOUT_MS", httpClientTimeoutMs)
	resp, err := httpClient.Get(url)
	if err != nil {
		return ""
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(io.LimitReader(resp.Body, maxHTTPRespBytes))
	if err != nil {
		return ""
	}
	return string(b)
}

// httpPost: POST with body (content-type application/json), like in the go backend.
func httpPost(url, body string) string {
	httpClient.Timeout = httpEnvTimeout("PYRO_HTTP_CLIENT_TIMEOUT_MS", httpClientTimeoutMs)
	resp, err := httpClient.Post(url, "application/json", strings.NewReader(body))
	if err != nil {
		return ""
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(io.LimitReader(resp.Body, maxHTTPRespBytes))
	if err != nil {
		return ""
	}
	return string(b)
}

// native executes a VM builtin (mirrors NATIVES in codegen_pyro.py).
// sandboxed: when true, the VM refuses network/machine natives.
// Enabled by the bit2 flag of .pyro (--sandbox in the compiler) or by
// PYRO_SANDBOX=1 in the environment (runtime policy on artifacts).
var sandboxed bool
var progArgs []string   // program args after the .pyro path (for the args() native)
var prngState uint64 = 0x853c49e6748fea9b
var vmStartTime = time.Now()

func splitmix64Next() uint64 {
	prngState += 0x9e3779b97f4a7c15
	z := prngState
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

func native(id int, a []Value) Value {
	switch id {
	case 0: // sqrt
		return vFloat(math.Sqrt(a[0].asFloat()))
	case 1: // pow
		return vFloat(math.Pow(a[0].asFloat(), a[1].asFloat()))
	case 2: // abs
		if a[0].k == kInt {
			if a[0].i < 0 {
				return vInt(-a[0].i)
			}
			return vInt(a[0].i)
		}
		return vFloat(math.Abs(a[0].asFloat()))
	case 3: // min
		if a[0].k == kInt && a[1].k == kInt {
			if a[0].i < a[1].i {
				return a[0]
			}
			return a[1]
		}
		return vFloat(math.Min(a[0].asFloat(), a[1].asFloat()))
	case 4: // max
		if a[0].k == kInt && a[1].k == kInt {
			if a[0].i > a[1].i {
				return a[0]
			}
			return a[1]
		}
		return vFloat(math.Max(a[0].asFloat(), a[1].asFloat()))
	case 5: // floor
		return vFloat(math.Floor(a[0].asFloat()))
	case 6: // ceil
		return vFloat(math.Ceil(a[0].asFloat()))
	case 7: // round
		return vFloat(math.Round(a[0].asFloat()))
	case 8: // to_string
		return vStr(a[0].String())
	case 9: // to_int
		switch a[0].k {
		case kInt:
			return a[0]
		case kFloat:
			return vInt(int64(a[0].f))
		case kBool:
			if a[0].b {
				return vInt(1)
			}
			return vInt(0)
		case kStr:
			n, err := strconv.ParseInt(strings.TrimSpace(a[0].s), 10, 64)
			if err != nil {
				fatal("[Cryo Security] to_int: '" + a[0].s + "' is not a valid integer")
			}
			return vInt(n)
		}
		fatal("to_int: non-convertible type")
	case 10: // to_number
		switch a[0].k {
		case kFloat:
			return a[0]
		case kInt:
			return vFloat(float64(a[0].i))
		case kStr:
			f, err := strconv.ParseFloat(strings.TrimSpace(a[0].s), 64)
			if err != nil {
				fatal("[Cryo Security] to_number: '" + a[0].s + "' is not a valid number")
			}
			return vFloat(f)
		}
		fatal("to_number: non-convertible type")
	case 11: // remove(map, key)
		if a[0].k != kMap {
			fatal("remove() applied to a non-map value")
		}
		delete(a[0].m, keyOf(a[1]))
		return vNull()
	case 12: // upper
		return vStr(strings.ToUpper(a[0].String()))
	case 13: // lower
		return vStr(strings.ToLower(a[0].String()))
	case 14: // trim
		return vStr(strings.TrimSpace(a[0].String()))
	case 15: // contains
		return vBool(strings.Contains(a[0].String(), a[1].String()))
	case 16: // find -> character index of the substring (or -1)
		s := a[0].String()
		idx := strings.Index(s, a[1].String())
		if idx < 0 {
			return vInt(-1)
		}
		return vInt(int64(utf8.RuneCountInString(s[:idx])))
	case 17: // replace(s, old, new) — all occurrences
		return vStr(strings.ReplaceAll(a[0].String(), a[1].String(), a[2].String()))
	case 18: // substr(s, start, n) — Unicode character slice with safe bounds (#30)
		return vStr(utf8Substr(a[0].String(), a[1].i, a[2].i))
	case 19: // split(s, sep) -> array of strings
		parts := strings.Split(a[0].String(), a[1].String())
		out := make([]Value, len(parts))
		for i, p := range parts {
			out[i] = vStr(p)
		}
		return vArr(out)
	case 20: // join(arr, sep)
		if a[0].k != kArray {
			fatal("join() applied to a non-array value")
		}
		parts := make([]string, len(*a[0].arr))
		for i, v := range *a[0].arr {
			parts[i] = v.String()
		}
		return vStr(strings.Join(parts, a[1].String()))
	case 21: // input(prompt) -> reads a line from stdin
		fmt.Print(a[0].String())
		line, _ := stdin.ReadString('\n')
		return vStr(strings.TrimRight(line, "\r\n"))
	case 22: // json_encode(v) -> JSON string
		b, err := json.Marshal(valueToGo(a[0]))
		if err != nil {
			fatal("json_encode: " + err.Error())
		}
		return vStr(string(b))
	case 23: // json_decode(s) -> dynamic value (map/array/scalar), lossless int64
		var raw interface{}
		dec := json.NewDecoder(strings.NewReader(a[0].String()))
		dec.UseNumber()
		if err := dec.Decode(&raw); err != nil {
			fatal("[Cryo] json_decode: invalid JSON: " + err.Error())
		}
		return goToValue(raw)
	case 24: // http_get(url) -> body (string); "" in case of error
		capNet(a[0].String(), "http_get()")
		return vStr(httpGet(a[0].String()))
	case 25: // http_post(url, body) -> response body (string)
		capNet(a[0].String(), "http_post()")
		return vStr(httpPost(a[0].String(), a[1].String()))
	case 26: // sleep(ms) -> pause; returns null
		ms := a[0].i
		if a[0].k == kFloat {
			ms = int64(a[0].f)
		}
		if ms > 0 {
			time.Sleep(time.Duration(ms) * time.Millisecond)
		}
		return vNull()
	case 27: // write_bytes(path, int[]) -> bool: writes bytes to a file
		capFS(false, a[0].String(), "write_bytes()")
		if a[1].k != kArray {
			return vBool(false)
		}
		src := *a[1].arr
		buf := make([]byte, len(src))
		for i, e := range src {
			buf[i] = byte(e.i & 0xFF)
		}
		return vBool(os.WriteFile(a[0].String(), buf, 0644) == nil)
	case 28: // read_file(path) -> string ("" on error)
		capFS(true, a[0].String(), "read_file()")
		data, err := os.ReadFile(a[0].String())
		if err != nil {
			return vStr("")
		}
		return vStr(string(data))
	case 29: // args() -> string[]: program args after the .pyro path
		out := make([]Value, len(progArgs))
		for i, s := range progArgs {
			out[i] = vStr(s)
		}
		return vArr(out)
	case 30: // http_serve(port, dir) -> serve a static directory (blocking)
		if sandboxed {
			fatal("[Cryo Security] Sandbox: http_serve() blocked by sandbox policy")
		}
		dir := a[1].String()
		fsrv := http.FileServer(http.Dir(dir))
		h := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if strings.HasSuffix(r.URL.Path, ".wasm") {
				w.Header().Set("Content-Type", "application/wasm")
			}
			fsrv.ServeHTTP(w, r)
		})
		fmt.Printf("[pyro] serving %s on http://localhost:%d\n", dir, a[0].i)
		srv := &http.Server{Addr: fmt.Sprintf(":%d", a[0].i), Handler: h,
			ReadTimeout: httpServerTimeout(), WriteTimeout: httpServerTimeout()}
		if err := srv.ListenAndServe(); err != nil {
			fatal("http_serve: " + err.Error())
		}
		return vNull()
	case 31: // clamp(x, lo, hi)
		if a[0].k == kInt && a[1].k == kInt && a[2].k == kInt {
			x, lo, hi := a[0].i, a[1].i, a[2].i
			if x < lo {
				return vInt(lo)
			}
			if x > hi {
				return vInt(hi)
			}
			return vInt(x)
		}
		x, lo, hi := a[0].asFloat(), a[1].asFloat(), a[2].asFloat()
		if x < lo {
			return vFloat(lo)
		}
		if x > hi {
			return vFloat(hi)
		}
		return vFloat(x)
	case 32: // sign(x) -> int (-1, 0, 1)
		f := a[0].asFloat()
		if f < 0 {
			return vInt(-1)
		}
		if f > 0 {
			return vInt(1)
		}
		return vInt(0)
	case 33: // gcd(a, b) -> int
		gx, gy := nativeInt(a[0]), nativeInt(a[1])
		if gx < 0 {
			gx = -gx
		}
		if gy < 0 {
			gy = -gy
		}
		for gy != 0 {
			gx, gy = gy, gx%gy
		}
		return vInt(gx)
	case 34: // hypot(a, b) -> number
		return vFloat(math.Hypot(a[0].asFloat(), a[1].asFloat()))
	case 35: // starts_with(s, prefix) -> bool
		return vBool(strings.HasPrefix(a[0].String(), a[1].String()))
	case 36: // ends_with(s, suffix) -> bool
		return vBool(strings.HasSuffix(a[0].String(), a[1].String()))
	case 37: // repeat(s, n) -> string  (n<0 treated as 0, bounded to prevent OOM)
		n := nativeInt(a[1])
		if n < 0 {
			n = 0
		}
		sv := a[0].String()
		if len(sv) > 0 && n > int64(maxRepeatBytes/len(sv)) {
			fatal(fmt.Sprintf("[Cryo Security] ResourceLimit: repeat() output exceeds %d bytes", maxRepeatBytes))
		}
		return vStr(strings.Repeat(sv, int(n)))
	case 38: // sort(arr) -> new array sorted ascending (stable)
		if a[0].k != kArray {
			fatal("sort() expects an array")
		}
		src := *a[0].arr
		cp := make([]Value, len(src))
		copy(cp, src)
		sort.SliceStable(cp, func(i, j int) bool { return nativeLess(cp[i], cp[j]) })
		return vArr(cp)
	case 39: // reverse(arr) -> new reversed array
		if a[0].k != kArray {
			fatal("reverse() expects an array")
		}
		src := *a[0].arr
		cp := make([]Value, len(src))
		for i, e := range src {
			cp[len(src)-1-i] = e
		}
		return vArr(cp)
	case 40: // slice(x, start, end) -> subarray/substring [start, end), safe bounds
		// Polymorphic over array|string so `xs[a..b]` and `s[a..b]` can lower to
		// the SAME call — the parser cannot know the operand's type (10.9).
		if a[0].k == kStr {
			return vStr(utf8CharSlice(a[0].s, nativeInt(a[1]), nativeInt(a[2])))
		}
		if a[0].k != kArray {
			fatal("slice() expects an array or a string")
		}
		src := *a[0].arr
		n := int64(len(src))
		start, end := nativeInt(a[1]), nativeInt(a[2])
		if start < 0 {
			start = 0
		}
		if end > n {
			end = n
		}
		if start > end {
			start = end
		}
		cp := make([]Value, end-start)
		copy(cp, src[start:end])
		return vArr(cp)
	case 41: // index_of(arr, x) -> first index of x by value equality, else -1
		if a[0].k != kArray {
			fatal("index_of() expects an array")
		}
		for i, e := range *a[0].arr {
			if valueEq(e, a[1]) {
				return vInt(int64(i))
			}
		}
		return vInt(-1)
	case 42: // pad_start(s, width, pad) -> string
		return vStr(nativePad(a[0].String(), int(nativeInt(a[1])), a[2].String(), true))
	case 43: // pad_end(s, width, pad) -> string
		return vStr(nativePad(a[0].String(), int(nativeInt(a[1])), a[2].String(), false))
	case 44: // concat(a, b) -> new array (elements of a then b)
		if a[0].k != kArray || a[1].k != kArray {
			fatal("concat() expects two arrays")
		}
		s1, s2 := *a[0].arr, *a[1].arr
		cp := make([]Value, 0, len(s1)+len(s2))
		cp = append(cp, s1...)
		cp = append(cp, s2...)
		return vArr(cp)
	case 45: // count(arr, x) -> number of elements equal to x
		if a[0].k != kArray {
			fatal("count() expects an array")
		}
		var n int64
		for _, e := range *a[0].arr {
			if valueEq(e, a[1]) {
				n++
			}
		}
		return vInt(n)
	case 46: // sum(arr) -> int if all int, else number
		if a[0].k != kArray {
			fatal("sum() expects an array")
		}
		src := *a[0].arr
		allInt := true
		for _, e := range src {
			if e.k == kFloat {
				allInt = false
			}
		}
		if allInt {
			var t int64
			for _, e := range src {
				t += e.i
			}
			return vInt(t)
		}
		var t float64
		for _, e := range src {
			t += e.asFloat()
		}
		return vFloat(t)
	case 47: // now_ms() -> int
		return vInt(time.Now().UnixMilli())
	case 48: // monotonic_ms() -> int
		return vInt(time.Since(vmStartTime).Milliseconds())
	case 49: // random() -> number [0.0, 1.0)
		r := float64(splitmix64Next()>>11) / 9007199254740992.0
		return vFloat(r)
	case 50: // random_int(lo, hi) -> int inclusive
		lo, hi := nativeInt(a[0]), nativeInt(a[1])
		if hi < lo {
			lo, hi = hi, lo
		}
		span := uint64(hi - lo + 1)
		val := lo + int64(splitmix64Next()%span)
		return vInt(val)
	case 51: // seed(n) -> void/null
		prngState = uint64(nativeInt(a[0]))
		return vNull()
	// ── HTTP server, roadmap 11.6 ──
	case 52: // http_listen(port) -> bool
		if sandboxed {
			fatal("[Cryo Security] Sandbox: http_listen() blocked by sandbox policy")
		}
		if httpListener != nil {
			httpListener.Close()
		}
		ln, err := net.Listen("tcp", ":"+strconv.FormatInt(nativeInt(a[0]), 10))
		if err != nil {
			return vBool(false)
		}
		httpListener = ln
		return vBool(true)
	case 53: // http_accept() -> map{method,path,query,body}, or null
		if httpListener == nil {
			fatal("http_accept() called before http_listen()")
		}
		if httpConn != nil {
			// The program skipped http_respond for the previous request; close
			// it rather than leaking the connection.
			httpConn.Close()
			httpConn = nil
		}
		// Always returns a MAP, never null: `req == null` cannot be written
		// reliably today (valueEq compares containers by their zero int, so a
		// map tests equal to null), and an empty method is a cleaner signal
		// anyway. A failed or malformed accept yields method "".
		empty := func() Value {
			m := map[any]Value{}
			m["method"] = vStr("")
			m["path"] = vStr("")
			m["query"] = vStr("")
			m["body"] = vStr("")
			return vMap(m)
		}
		c, err := httpListener.Accept()
		if err != nil {
			return empty()
		}
		// An idle or trickling client is dropped at the deadline instead of
		// holding the sequential server (L-09).
		c.SetReadDeadline(time.Now().Add(httpServerTimeout()))
		method, path, query, body, hdrs, ok := httpParseRequest(c)
		if !ok {
			c.Close()
			return empty()
		}
		httpConn = c
		m := map[any]Value{}
		m["method"] = vStr(method)
		m["path"] = vStr(path)
		m["query"] = vStr(query)
		m["body"] = vStr(body)
		// Headers share the flat map under a `header:` prefix, lowercased.
		// Flat because the Cryo side is `map<string,string>`; a nested map
		// would not survive `as map<string,string>`.
		for hk, hv := range hdrs {
			m["header:"+hk] = vStr(hv)
		}
		return vMap(m)
	case 54: // http_respond(status, content_type, body) -> bool
		if httpConn == nil {
			return vBool(false)
		}
		status := nativeInt(a[0])
		ctype := a[1].String()
		payload := a[2].String()
		resp := "HTTP/1.1 " + strconv.FormatInt(status, 10) + " " + httpStatusText(status) + "\r\n" +
			"Content-Type: " + ctype + "\r\n" +
			"Content-Length: " + strconv.Itoa(len(payload)) + "\r\n" +
			"Connection: close\r\n\r\n" + payload
		// A client that stops reading must not hold the server either.
		httpConn.SetWriteDeadline(time.Now().Add(httpServerTimeout()))
		_, werr := httpConn.Write([]byte(resp))
		httpConn.Close()
		httpConn = nil
		return vBool(werr == nil)

	// ── filesystem & process, roadmap 11.7 ──
	// Pure queries (exists/is_dir/size/list) are ungated: they reveal only what
	// a path lookup reveals. Everything that MUTATES the machine or reads its
	// environment is sandbox-gated, matching read_file/write_bytes.
	case 55: // file_exists(path) -> bool
		_, err := os.Stat(a[0].String())
		return vBool(err == nil)
	case 56: // is_dir(path) -> bool
		st, err := os.Stat(a[0].String())
		return vBool(err == nil && st.IsDir())
	case 57: // list_dir(path) -> string[] (names only, sorted; empty on error)
		ents, err := os.ReadDir(a[0].String())
		if err != nil {
			return vArr([]Value{})
		}
		names := make([]string, 0, len(ents))
		for _, e := range ents {
			names = append(names, e.Name())
		}
		sort.Strings(names) // deterministic: the C runtime sorts too
		out := make([]Value, len(names))
		for i, n := range names {
			out[i] = vStr(n)
		}
		return vArr(out)
	case 58: // make_dir(path) -> bool (creates parents; true if it already exists)
		capFS(false, a[0].String(), "make_dir()")
		return vBool(os.MkdirAll(a[0].String(), 0o755) == nil)
	case 59: // delete_file(path) -> bool
		capFS(false, a[0].String(), "delete_file()")
		// FILES ONLY, and deliberately not recursive. Go's os.Remove would
		// also drop an empty directory, but MSVCRT's remove() will not and
		// POSIX's will — so left alone this one call would mean three
		// different things. Directory removal is simply not offered yet.
		if st, err := os.Stat(a[0].String()); err == nil && st.IsDir() {
			return vBool(false)
		}
		return vBool(os.Remove(a[0].String()) == nil)
	case 60: // file_size(path) -> int (-1 when it cannot be read)
		st, err := os.Stat(a[0].String())
		if err != nil {
			return vInt(-1)
		}
		return vInt(st.Size())
	case 61: // write_file(path, content) -> bool
		capFS(false, a[0].String(), "write_file()")
		return vBool(os.WriteFile(a[0].String(), []byte(a[1].String()), 0o644) == nil)
	case 62: // env(name) -> string ("" when unset)
		capEnv(a[0].String(), "env()")
		return vStr(os.Getenv(a[0].String()))
	case 63: // exec(cmd) -> string (stdout; "" on failure)
		capExec(a[0].String(), "exec()")
		var cmd *exec.Cmd
		if runtime.GOOS == "windows" {
			cmd = exec.Command("cmd", "/C", a[0].String())
		} else {
			// Absolute, as popen() in the C VM does it: looked up through PATH,
			// an empty PATH made every exec() return "" with no error.
			cmd = exec.Command("/bin/sh", "-c", a[0].String())
		}
		outBytes, err := cmd.Output()
		if err != nil && len(outBytes) == 0 {
			return vStr("")
		}
		return vStr(string(outBytes))

	// ── persistence, roadmap 11.8 ──
	case 64: // write_file_atomic(path, content) -> bool
		if sandboxed {
			capFS(false, a[0].String(), "write_file_atomic()")
		}
		// Write a sibling temp file, flush it to disk, then rename over the
		// target. A reader then sees either the old file or the new one, never
		// the truncated middle that a plain write leaves behind on a crash.
		// The temp file is a SIBLING so the rename stays on one filesystem —
		// across devices it would be a copy, which is not atomic.
		{
			path := a[0].String()
			tmp := path + ".tmp"
			f, err := os.Create(tmp)
			if err != nil {
				return vBool(false)
			}
			if _, err = f.WriteString(a[1].String()); err != nil {
				f.Close()
				os.Remove(tmp)
				return vBool(false)
			}
			if err = f.Sync(); err != nil {
				f.Close()
				os.Remove(tmp)
				return vBool(false)
			}
			if err = f.Close(); err != nil {
				os.Remove(tmp)
				return vBool(false)
			}
			// os.Rename replaces an existing target on Windows too.
			if err = os.Rename(tmp, path); err != nil {
				os.Remove(tmp)
				return vBool(false)
			}
			return vBool(true)
		}
	case 65: // url_decode(s) -> string  (percent-decoding, '+' is a space)
		{
			in := a[0].String()
			var b strings.Builder
			for i := 0; i < len(in); i++ {
				switch {
				case in[i] == '+':
					b.WriteByte(' ')
				case in[i] == '%' && i+2 < len(in):
					hi, ok1 := unhex(in[i+1])
					lo, ok2 := unhex(in[i+2])
					if ok1 && ok2 {
						b.WriteByte(hi<<4 | lo)
						i += 2
					} else {
						b.WriteByte(in[i]) // malformed: pass through
					}
				default:
					b.WriteByte(in[i])
				}
			}
			return vStr(b.String())
		}
	case 66: // url_encode(s) -> string
		{
			const hexd = "0123456789ABCDEF"
			in := a[0].String()
			var b strings.Builder
			for i := 0; i < len(in); i++ {
				ch := in[i]
				if (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
					(ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
					ch == '.' || ch == '~' {
					b.WriteByte(ch)
				} else {
					b.WriteByte('%')
					b.WriteByte(hexd[ch>>4])
					b.WriteByte(hexd[ch&0x0F])
				}
			}
			return vStr(b.String())
		}
	// ── embedded assets, roadmap 11.9 ──
	case 67: // asset(name) -> string ("" when absent)
		return vStr(assets[a[0].String()])
	case 68: // asset_names() -> string[] (sorted, so every engine agrees)
		names := make([]string, 0, len(assets))
		for k := range assets {
			names = append(names, k)
		}
		sort.Strings(names)
		out := make([]Value, len(names))
		for i, n := range names {
			out[i] = vStr(n)
		}
		return vArr(out)
	// ── Phase 16 / B2 (L-04) & B3 (L-03): crypto + append_file ──
	case 69: // sha256(s) -> lowercase hex string
		h := sha256.Sum256([]byte(a[0].String()))
		return vStr(hex.EncodeToString(h[:]))
	case 70: // hmac_sha256(key, msg) -> lowercase hex string
		mac := hmac.New(sha256.New, []byte(a[0].String()))
		mac.Write([]byte(a[1].String()))
		return vStr(hex.EncodeToString(mac.Sum(nil)))
	case 71: // random_token(n) -> 2*n lowercase hex chars from CSPRNG
		n := int(a[0].i)
		if a[0].k == kFloat {
			n = int(a[0].f)
		}
		if n <= 0 {
			return vStr("")
		}
		buf := make([]byte, n)
		if _, err := rand.Read(buf); err != nil {
			fatal("random_token: OS CSPRNG failed: " + err.Error())
		}
		return vStr(hex.EncodeToString(buf))
	case 72: // append_file(path, text) -> bool
		path := a[0].String()
		capFS(false, path, "append_file()")
		f, err := os.OpenFile(path, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0644)
		if err != nil {
			return vBool(false)
		}
		_, werr := f.WriteString(a[1].String())
		cerr := f.Close()
		return vBool(werr == nil && cerr == nil)
	case 73: // typeof(v) -> string ("null"|"bool"|"int"|"number"|"string"|"array"|"map"|"fn")
		switch a[0].k {
		case kNull:
			return vStr("null")
		case kBool:
			return vStr("bool")
		case kInt:
			return vStr("int")
		case kFloat:
			return vStr("number")
		case kStr:
			return vStr("string")
		case kArray:
			return vStr("array")
		case kMap:
			return vStr("map")
		case kFunc:
			return vStr("fn")
		default:
			return vStr("unknown")
		}
	case 74: // byte_len(s) -> UTF-8 byte length (#30)
		return vInt(int64(len(a[0].String())))
	case 75: // read_bytes(path) -> int[] (unsigned byte values 0..255; empty on error)
		path := a[0].String()
		capFS(true, path, "read_bytes()")
		raw, err := os.ReadFile(path)
		if err != nil {
			return vArr([]Value{})
		}
		out := make([]Value, len(raw))
		for i, b := range raw {
			out[i] = vInt(int64(b))
		}
		return vArr(out)
	case 76: // self_exe() -> string (absolute path of current executable)
		exe, err := os.Executable()
		if err != nil {
			return vStr("")
		}
		return vStr(exe)
	case 77: // run_pyro(path, args) -> int (0 on success, 1 on error)
		path := a[0].String()
		capFS(true, path, "run_pyro()")
		var cargs []string
		if len(a) > 1 && a[1].k == kArray && a[1].arr != nil {
			cargs = make([]string, len(*a[1].arr))
			for i, v := range *a[1].arr {
				cargs[i] = v.String()
			}
		}
		return vInt(runChildPyro(path, cargs))
	case 78: // pyro_run_capture(path, args, force_sandbox) -> map
		path := a[0].String()
		capFS(true, path, "pyro_run_capture()")
		var cargs []string
		if len(a) > 1 && a[1].k == kArray && a[1].arr != nil {
			cargs = make([]string, len(*a[1].arr))
			for i, v := range *a[1].arr {
				cargs[i] = v.String()
			}
		}
		forceSb := len(a) > 2 && a[2].truthy()
		return runChildCaptured(path, cargs, forceSb)
	case 79: // pyro_call(path, fn_name, fn_args, force_sandbox) -> map
		path := a[0].String()
		capFS(true, path, "pyro_call()")
		fnName := a[1].String()
		var fnArgs []Value
		if len(a) > 2 && a[2].k == kArray && a[2].arr != nil {
			fnArgs = make([]Value, len(*a[2].arr))
			copy(fnArgs, *a[2].arr)
		}
		forceSb := len(a) > 3 && a[3].truthy()
		return callChildCaptured(path, fnName, fnArgs, forceSb)
	case 80: // polyglot_exec(lang, code, input_json) -> map
		return runPolyglotExec(a[0].String(), a[1].String(), a[2].String())
	// ── Phase 19: OS multi-threading, channels, mutexes & atomics ──
	case 81: // cpu_count() -> int
		return vInt(int64(runtime.NumCPU()))
	case 84: // chan_new(capacity) -> int
		return vInt(chanNew(nativeInt(a[0])))
	case 85: // chan_send(ch, val) -> bool
		return vBool(chanSend(nativeInt(a[0]), a[1]))
	case 86: // chan_recv(ch) -> any
		return chanRecv(nativeInt(a[0]))
	case 87: // chan_try_recv(ch) -> map {ok, value, closed}
		return chanTryRecv(nativeInt(a[0]))
	case 88: // chan_close(ch) -> null
		chanClose(nativeInt(a[0]))
		return vNull()
	case 89: // mutex_new() -> int
		return vInt(mutexNew())
	case 90: // mutex_lock(m) -> null
		mutexLock(nativeInt(a[0]))
		return vNull()
	case 91: // mutex_unlock(m) -> null
		mutexUnlock(nativeInt(a[0]))
		return vNull()
	case 92: // atomic_new(init) -> int
		return vInt(atomicNew(nativeInt(a[0])))
	case 93: // atomic_load(a) -> int
		return vInt(atomicLoad(nativeInt(a[0])))
	case 94: // atomic_store(a, val) -> null
		atomicStore(nativeInt(a[0]), nativeInt(a[1]))
		return vNull()
	case 95: // atomic_add(a, delta) -> int (returns new value)
		return vInt(atomicAdd(nativeInt(a[0]), nativeInt(a[1])))
	case 96: // atomic_cas(a, old, new) -> bool
		return vBool(atomicCAS(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2])))
	// ── Phase 21: game-engine math, shared typed buffers & native graphics ──
	case 97: // sin(x)
		return vFloat(math.Sin(a[0].asFloat()))
	case 98: // cos(x)
		return vFloat(math.Cos(a[0].asFloat()))
	case 99: // tan(x)
		return vFloat(math.Tan(a[0].asFloat()))
	case 100: // atan2(y, x)
		return vFloat(math.Atan2(a[0].asFloat(), a[1].asFloat()))
	case 101: // exp(x)
		return vFloat(math.Exp(a[0].asFloat()))
	case 102: // log(x)
		return vFloat(math.Log(a[0].asFloat()))
	case 103: // monotonic_us()
		return vInt(time.Since(vmStartTime).Microseconds())
	case 104: // fbuf_new(len) -> int
		return vInt(fbufNew(nativeInt(a[0])))
	case 105: // fbuf_get(h, idx) -> number
		return vFloat(fbufGet(nativeInt(a[0]), nativeInt(a[1])))
	case 106: // fbuf_set(h, idx, val) -> null
		fbufSet(nativeInt(a[0]), nativeInt(a[1]), a[2].asFloat())
		return vNull()
	case 107: // fbuf_len(h) -> int
		return vInt(fbufLen(nativeInt(a[0])))
	case 108: // fbuf_free(h) -> null
		fbufFree(nativeInt(a[0]))
		return vNull()
	case 109: // surf_new(w, h) -> int
		return vInt(surfNew(nativeInt(a[0]), nativeInt(a[1])))
	case 110: // surf_clear(s, argb) -> null
		surfClear(nativeInt(a[0]), uint32(nativeInt(a[1])))
		return vNull()
	case 111: // surf_set(s, x, y, argb) -> null
		surfSet(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2]), uint32(nativeInt(a[3])))
		return vNull()
	case 112: // surf_get(s, x, y) -> int
		return vInt(surfGet(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2])))
	case 113: // surf_rect(s, x, y, w, h, argb) -> null
		surfRect(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2]), nativeInt(a[3]), nativeInt(a[4]), uint32(nativeInt(a[5])))
		return vNull()
	case 114: // surf_line(s, x0, y0, x1, y1, argb) -> null
		surfLine(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2]), nativeInt(a[3]), nativeInt(a[4]), uint32(nativeInt(a[5])))
		return vNull()
	case 115: // surf_circle(s, cx, cy, r, argb) -> null
		surfCircle(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2]), nativeInt(a[3]), uint32(nativeInt(a[4])))
		return vNull()
	case 116: // surf_tri(s, coords, argb) -> null
		surfTri(nativeInt(a[0]), a[1], uint32(nativeInt(a[2])))
		return vNull()
	case 117: // surf_blit(dst, src, dx, dy) -> null
		surfBlit(nativeInt(a[0]), nativeInt(a[1]), nativeInt(a[2]), nativeInt(a[3]))
		return vNull()
	case 118: // surf_save_bmp(s, path) -> bool
		return vBool(surfSaveBMP(nativeInt(a[0]), a[1].String()))
	case 119: // surf_free(s) -> null
		surfFree(nativeInt(a[0]))
		return vNull()

	}
	fatal(fmt.Sprintf("unknown native builtin: id=%d", id))
	return vNull()
}

// ── Phase 26: Production Cryptography Natives (120–125) ──────

func pbkdf2SHA256(password, salt []byte, iter, keyLen int) []byte {
	const hashLen = 32
	numBlocks := (keyLen + hashLen - 1) / hashLen
	dk := make([]byte, 0, numBlocks*hashLen)
	var blk [4]byte
	for b := 1; b <= numBlocks; b++ {
		prf := hmac.New(sha256.New, password)
		prf.Write(salt)
		blk[0] = byte(b >> 24)
		blk[1] = byte(b >> 16)
		blk[2] = byte(b >> 8)
		blk[3] = byte(b)
		prf.Write(blk[:])
		u := prf.Sum(nil)
		t := make([]byte, len(u))
		copy(t, u)
		for i := 2; i <= iter; i++ {
			prf.Reset()
			prf.Write(u)
			u = prf.Sum(u[:0])
			for j := range t {
				t[j] ^= u[j]
			}
		}
		dk = append(dk, t...)
	}
	return dk[:keyLen]
}

func callCryptoNative(id int, a []Value) (Value, string) {
	switch id {
	case 120: // sha512(s) -> hex string
		h := sha512.Sum512([]byte(a[0].String()))
		return vStr(hex.EncodeToString(h[:])), ""
	case 121: // pbkdf2_sha256(password, salt, iterations, dk_len) -> hex string
		pw := []byte(a[0].String())
		salt := []byte(a[1].String())
		iters := int(nativeInt(a[2]))
		dkLen := int(nativeInt(a[3]))
		if iters < 1 || iters > 1000000 || dkLen < 1 || dkLen > 64 {
			return vNull(), "[Cryo Crypto] pbkdf2_sha256: invalid parameters (iterations 1..1000000, dk_len 1..64)"
		}
		dk := pbkdf2SHA256(pw, salt, iters, dkLen)
		return vStr(hex.EncodeToString(dk)), ""
	case 122: // aes_gcm_encrypt(key_hex, plaintext, aad) -> "v1:<nonce>:<ct>:<tag>"
		key, err := hex.DecodeString(strings.TrimSpace(a[0].String()))
		if err != nil || len(key) != 32 {
			return vNull(), "[Cryo Crypto] aes_gcm: key must be 64 hex chars (32 bytes)"
		}
		pt := []byte(a[1].String())
		if len(pt) > 33554432 {
			return vNull(), "[Cryo Security] ResourceLimit: aes_gcm_encrypt exceeds max plaintext (32MB)"
		}
		aad := []byte(a[2].String())
		block, err := aes.NewCipher(key)
		if err != nil {
			return vNull(), "[Cryo Crypto] aes_gcm_encrypt: cipher init failed"
		}
		gcm, err := cipher.NewGCM(block)
		if err != nil {
			return vNull(), "[Cryo Crypto] aes_gcm_encrypt: gcm init failed"
		}
		nonce := make([]byte, 12)
		if _, err := rand.Read(nonce); err != nil {
			return vNull(), "[Cryo Crypto] aes_gcm_encrypt: CSPRNG failed"
		}
		sealed := gcm.Seal(nil, nonce, pt, aad)
		ct := sealed[:len(sealed)-16]
		tag := sealed[len(sealed)-16:]
		return vStr("v1:" + hex.EncodeToString(nonce) + ":" + hex.EncodeToString(ct) + ":" + hex.EncodeToString(tag)), ""
	case 123: // aes_gcm_decrypt(key_hex, ciphertext, aad) -> plaintext
		key, err := hex.DecodeString(strings.TrimSpace(a[0].String()))
		if err != nil || len(key) != 32 {
			return vNull(), "[Cryo Crypto] aes_gcm: key must be 64 hex chars (32 bytes)"
		}
		parts := strings.Split(strings.TrimSpace(a[1].String()), ":")
		if len(parts) != 4 || parts[0] != "v1" {
			return vNull(), "[Cryo Crypto] aes_gcm_decrypt: authentication failed"
		}
		nonce, e1 := hex.DecodeString(parts[1])
		ct, e2 := hex.DecodeString(parts[2])
		tag, e3 := hex.DecodeString(parts[3])
		if e1 != nil || e2 != nil || e3 != nil || len(nonce) != 12 || len(tag) != 16 {
			return vNull(), "[Cryo Crypto] aes_gcm_decrypt: authentication failed"
		}
		block, err := aes.NewCipher(key)
		if err != nil {
			return vNull(), "[Cryo Crypto] aes_gcm_decrypt: authentication failed"
		}
		gcm, err := cipher.NewGCM(block)
		if err != nil {
			return vNull(), "[Cryo Crypto] aes_gcm_decrypt: authentication failed"
		}
		combined := make([]byte, len(ct)+len(tag))
		copy(combined, ct)
		copy(combined[len(ct):], tag)
		pt, err := gcm.Open(nil, nonce, combined, []byte(a[2].String()))
		if err != nil {
			return vNull(), "[Cryo Crypto] aes_gcm_decrypt: authentication failed"
		}
		return vStr(string(pt)), ""
	case 124: // base64url_encode(s) -> string
		return vStr(base64.RawURLEncoding.EncodeToString([]byte(a[0].String()))), ""
	case 125: // base64url_decode(s) -> string
		raw := strings.TrimRight(strings.TrimSpace(a[0].String()), "=")
		dec, err := base64.RawURLEncoding.DecodeString(raw)
		if err != nil {
			return vNull(), "[Cryo Crypto] base64url_decode: invalid base64url"
		}
		return vStr(string(dec)), ""
	}
	return vNull(), fmt.Sprintf("unknown crypto native: id=%d", id)
}

func binOp(op byte, a, b Value) (Value, string) {
	if op == opADD && (a.k == kStr || b.k == kStr) {
		return vStr(a.String() + b.String()), ""
	}
	if op == opEQ || op == opNE {
		eq := valueEq(a, b)
		if op == opNE {
			eq = !eq
		}
		return vBool(eq), ""
	}
	if a.k == kStr || b.k == kStr {
		switch op {
		case opLT:
			return vBool(a.String() < b.String()), ""
		case opGT:
			return vBool(a.String() > b.String()), ""
		case opLE:
			return vBool(a.String() <= b.String()), ""
		case opGE:
			return vBool(a.String() >= b.String()), ""
		}
	}
	if a.k == kFloat || b.k == kFloat {
		x, y := a.asFloat(), b.asFloat()
		switch op {
		case opADD:
			return vFloat(x + y), ""
		case opSUB:
			return vFloat(x - y), ""
		case opMUL:
			return vFloat(x * y), ""
		case opDIV:
			return vFloat(x / y), ""
		case opMOD:
			return vFloat(math.Mod(x, y)), ""
		case opLT:
			return vBool(x < y), ""
		case opGT:
			return vBool(x > y), ""
		case opLE:
			return vBool(x <= y), ""
		case opGE:
			return vBool(x >= y), ""
		}
	}
	x, y := a.i, b.i
	switch op {
	case opADD:
		s := x + y
		if (y > 0 && s < x) || (y < 0 && s > x) {
			return vNull(), "[Cryo Security] Overflow: integer addition"
		}
		return vInt(s), ""
	case opSUB:
		s := x - y
		if (y < 0 && s < x) || (y > 0 && s > x) {
			return vNull(), "[Cryo Security] Overflow: integer subtraction"
		}
		return vInt(s), ""
	case opMUL:
		if x == 0 || y == 0 {
			return vInt(0), ""
		}
		s := x * y
		if (x == -1 && y == -1<<63) || (y == -1 && x == -1<<63) || s/y != x {
			return vNull(), "[Cryo Security] Overflow: integer multiplication"
		}
		return vInt(s), ""
	case opDIV:
		if y == 0 {
			return vNull(), "[Cryo Security] DivByZero: integer division"
		}
		if x == -1<<63 && y == -1 {
			return vNull(), "[Cryo Security] Overflow: INT64_MIN / -1"
		}
		return vInt(x / y), ""
	case opMOD:
		if y == 0 {
			return vNull(), "[Cryo Security] DivByZero: modulo"
		}
		if x == -1<<63 && y == -1 {
			return vInt(0), ""
		}
		return vInt(x % y), ""
	case opBAND:
		return vInt(x & y), ""
	case opBOR:
		return vInt(x | y), ""
	case opBXOR:
		return vInt(x ^ y), ""
	case opSHL:
		return vInt(x << uint(y)), ""
	case opSHR:
		return vInt(x >> uint(y)), ""
	case opLT:
		return vBool(x < y), ""
	case opGT:
		return vBool(x > y), ""
	case opLE:
		return vBool(x <= y), ""
	case opGE:
		return vBool(x >= y), ""
	}
	fatal("invalid opcode in bytecode")
	return vNull(), ""
}

func sameMap(m1, m2 map[any]Value) bool {
	if m1 == nil && m2 == nil {
		return true
	}
	if m1 == nil || m2 == nil {
		return false
	}
	return reflect.ValueOf(m1).Pointer() == reflect.ValueOf(m2).Pointer()
}

func valueEq(a, b Value) bool {
	if a.k == kNull || b.k == kNull {
		return a.k == kNull && b.k == kNull
	}
	if a.k == kStr || b.k == kStr {
		return a.String() == b.String()
	}
	if a.k == kFloat || b.k == kFloat {
		return a.asFloat() == b.asFloat()
	}
	if a.k == kBool || b.k == kBool {
		return a.truthy() == b.truthy()
	}
	if a.k == kArray || b.k == kArray {
		return a.k == b.k && a.arr == b.arr
	}
	if a.k == kMap || b.k == kMap {
		return a.k == b.k && sameMap(a.m, b.m)
	}
	if a.k == kFunc || b.k == kFunc {
		return a.k == b.k && a.i == b.i && a.arr == b.arr
	}
	return a.k == b.k && a.i == b.i
}

const usage = `usage: pyrovm [options] program.pyro [args...]

  --debug              stop before the first statement and read commands
  --source=FILE        the .cryo source, so the debugger can show lines
  --profile            sample the running program and report time per function
  --profile-hz=N       sampling rate, default 1000
  --profile-out=FILE   write the profile there instead of stderr
  --key=KEY            verify the .pyro signature: refuses a file that does not
                       match the key, and refuses an UNSIGNED one. Also read
                       from PYRO_KEY, or PYRO_KEY_FILE for a path — prefer
                       those, as argv is visible to every process on the box.
`

// 13.4 — set by --cpuprofile; empty means no profiling and no cost.
var cpuProfPath string

// cpuStop is invoked before any os.Exit so the profile is flushed.
// (profStop already exists in profile.go for the 11.25 sampler.)
var cpuStop func()

// ── a VM that carries its own program (14.x: independence) ──
//
// The VM binary already needed nothing but the operating system's own DLLs —
// no Go, no C, no Python — but it had no way to carry the program, so running
// anything meant shipping `pyrovm.exe` plus a `.pyro` plus, in practice, the
// Python CLI that produced it.
//
// `pyro bundle` copies this binary and appends the bytecode followed by a
// 16-byte trailer: an 8-byte big-endian length, then the magic below. The
// result is ONE executable that runs on a machine with no toolchain of any
// kind installed.
//
// THE TRAILER IS AT THE VERY END so detection is a single read at a known
// offset, and so appending leaves the original PE image untouched — Windows
// ignores trailing bytes after the sections, which is what makes this work
// without a linker.
//
// Format, so the C VM can read exactly the same bundles:
//
//	[ … PE image … ][ bytecode (n bytes) ][ uint64be n ][ "PYROBND1" ]
const bundleMagic = "PYROBND1"

// embeddedProgram returns the bundled bytecode, or nil when this is a plain
// VM. A trailer that is present but inconsistent is a HARD ERROR rather than
// a fall-through to "plain VM": a truncated bundle would otherwise silently
// start asking for a file argument, and the operator would be told the
// command line is wrong when the executable is.
func embeddedProgram() []byte {
	exe, err := os.Executable()
	if err != nil {
		return nil
	}
	f, err := os.Open(exe)
	if err != nil {
		return nil
	}
	defer f.Close()
	st, err := f.Stat()
	trailer := int64(8 + len(bundleMagic))
	if err != nil || st.Size() < trailer {
		return nil
	}
	tail := make([]byte, trailer)
	if _, err := f.ReadAt(tail, st.Size()-trailer); err != nil {
		return nil
	}
	if string(tail[8:]) != bundleMagic {
		return nil // a plain VM, which is not an error
	}
	n := int64(binary.BigEndian.Uint64(tail[:8]))
	if n <= 0 || n > st.Size()-trailer {
		fatal("this executable carries a corrupt bundle: it claims " +
			strconv.FormatInt(n, 10) + " bytes of bytecode but only " +
			strconv.FormatInt(st.Size()-trailer, 10) + " are available")
	}
	payload := make([]byte, n)
	if _, err := f.ReadAt(payload, st.Size()-trailer-n); err != nil {
		fatal("this executable carries an unreadable bundle: " + err.Error())
	}
	// Check the bytecode magic HERE rather than letting load() do it. A
	// length that happens to fit but points at the wrong bytes would
	// otherwise be reported as "invalid .pyro file (magic)" — and for a
	// bundled executable there is no .pyro file, so that sends the
	// operator looking for one.
	if len(payload) < 4 || string(payload[0:4]) != "PYRO" {
		fatal("this executable carries a corrupt bundle: the payload is " +
			"not Pyro bytecode")
	}
	return payload
}

func main() {
	if p := os.Getenv("PYRO_CPUPROFILE"); p != "" {
		cpuProfPath = p
	}
	// Options come before the program; everything after it belongs to the
	// program (the args() native), so a script's own --debug is left alone.
	args := os.Args[1:]
	source := ""
	keySpec := ""
	debugging := false
	// A BUNDLED executable parses NO options from the command line.
	// With the program inside the binary there is no file argument to
	// separate the VM's flags from the program's, so every argument has
	// to belong to the program: `emp.exe --porta 8080` must reach args()
	// intact. The first test of this did exactly that and the VM
	// rejected --porta as its own unknown option.
	//
	// VM settings still arrive through the ENVIRONMENT, where they
	// already could: PYRO_SANDBOX, PYRO_POLICY, PYRO_KEY / PYRO_KEY_FILE
	// and PYRO_CPUPROFILE. That is the only split that works once the
	// delimiter is gone.
	embedded := embeddedProgram()
	for embedded == nil && len(args) > 0 && strings.HasPrefix(args[0], "--") {
		a := args[0]
		args = args[1:]
		val := ""
		if i := strings.IndexByte(a, '='); i >= 0 {
			a, val = a[:i], a[i+1:]
		}
		switch a {
		case "--cpuprofile":
			// 13.4 — a CPU profile OF THE VM, not of the Cryo program.
			// --profile (11.25) samples the running program's Cryo functions;
			// this samples the interpreter itself, which is the only way to
			// answer where the VM's time actually goes rather than guessing at
			// the dispatch loop again.
			// this loop uses `--flag=value`, so take it from val
			if val != "" {
				cpuProfPath = val
			} else if len(args) > 0 {
				cpuProfPath = args[0]
				args = args[1:]
			}
		case "--debug":
			debugging = true
		case "--source":
			source = val
		case "--profile":
			profOn = true
		case "--profile-hz":
			n, err := strconv.Atoi(val)
			if err != nil || n <= 0 {
				fatal("--profile-hz needs a positive number, got " + val)
			}
			profHz = n
		case "--profile-out":
			profOut = val
		case "--key":
			keySpec = val
		case "--sandbox":
			sandboxed = true
		case "--max-steps":
			n, err := strconv.ParseInt(val, 10, 64)
			if err != nil || n < 0 {
				fatal("--max-steps needs a non-negative integer, got " + val)
			}
			vmMaxSteps = n
		case "--timeout-ms":
			n, err := strconv.ParseInt(val, 10, 64)
			if err != nil || n < 0 {
				fatal("--timeout-ms needs a non-negative integer, got " + val)
			}
			vmTimeoutMs = n
		case "--help", "-h":
			fmt.Print(usage)
			return
		default:
			fatal("unknown option " + a + "\n" + usage)
		}
	}
	// Before the program is read: a configured key decides whether we are
	// willing to run it at all (11.14). That applies to a bundled program
	// exactly as it does to a file — a signature check that could be
	// sidestepped by appending the bytecode instead of passing it would not
	// be a signature check.
	loadSigningKey(keySpec)
	var data []byte
	if embedded != nil {
		// A bundled executable takes NO file argument, so every argument on
		// the command line belongs to the program. `emp.exe --porta 8080`
		// must reach args() intact rather than being read as a path.
		data = embedded
		progArgs = args
	} else {
		if len(args) < 1 {
			fatal(usage)
		}
		var err error
		data, err = os.ReadFile(args[0])
		if err != nil {
			fatal("could not read: " + err.Error())
		}
		progArgs = args[1:] // exposed to the program via the args() native
	}
	if spec := os.Getenv("PYRO_POLICY"); spec != "" {
		// A policy implies the sandbox: deny by default, grant what is listed.
		sandboxed = true
		parsePolicyInto(&policy, spec)
	}
	if os.Getenv("PYRO_SANDBOX") == "1" {
		sandboxed = true
	}
	if vmMaxSteps == 0 {
		if sv := os.Getenv("PYRO_MAX_STEPS"); sv != "" {
			if n, err := strconv.ParseInt(sv, 10, 64); err == nil && n > 0 {
				vmMaxSteps = n
			}
		}
	}
	if vmTimeoutMs == 0 {
		if tv := os.Getenv("PYRO_TIMEOUT_MS"); tv != "" {
			if n, err := strconv.ParseInt(tv, 10, 64); err == nil && n > 0 {
				vmTimeoutMs = n
			}
		}
	}
	if vmTimeoutMs > 0 {
		vmDeadline = time.Now().Add(time.Duration(vmTimeoutMs) * time.Millisecond)
	}
	// progArgs was set above, where the program was chosen: a BUNDLED
	// executable consumes no file argument, so re-slicing here would eat
	// the program's first real argument.
	prog := load(data)
	if debugging {
		if len(prog.dbg) == 0 {
			// Without the debug section there are no lines to stop at, and a
			// prompt that can only step opcodes is not what was asked for.
			fatal("this .pyro has no debug section — recompile without stripping it")
		}
		dbg = newDebugger(prog, source)
		dbgOn = true
	}
	if cpuProfPath != "" {
		f, err := os.Create(cpuProfPath)
		if err == nil {
			pprof.StartCPUProfile(f)
			// Stopped explicitly rather than by defer: a Cryo program can end
			// through fatal()/os.Exit, and a deferred stop never runs then —
			// which produces an EMPTY profile file and looks like the profiler
			// is broken rather than like the program exited.
			defer func() {
				pprof.StopCPUProfile()
				f.Close()
			}()
			cpuStop = func() {
				pprof.StopCPUProfile()
				f.Close()
			}
		}
	}
	run(prog)
	if cpuStop != nil {
		cpuStop()
		cpuStop = nil
	}
}

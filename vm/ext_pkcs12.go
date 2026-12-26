// Links the PKCS#12 decoder, which the standard library does not have.
package main

import (
	"crypto/x509"

	pkcs12 "software.sslmate.com/src/go-pkcs12"
)

func init() {
	decodePFX = func(data []byte, password string) (any, *x509.Certificate, []*x509.Certificate, error) {
		return pkcs12.DecodeChain(data, password)
	}
}

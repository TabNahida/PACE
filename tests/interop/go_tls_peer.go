// Run with: go run tests/interop/go_tls_peer.go <pace_bogo_shim> <test certificate directory>
package main

import (
	"bytes"
	"context"
	"crypto"
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/binary"
	"encoding/pem"
	"fmt"
	"io"
	"math/big"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"time"
)

func exchange(shim, fixtures string, paceIsServer bool, version uint16, group tls.CurveID, cipher uint16, ech, clientAuth bool) error {
	cert := filepath.Join(fixtures, "localhost.pem")
	key := filepath.Join(fixtures, "localhost-key.pem")
	root := filepath.Join(fixtures, "ca.pem")
	pair, err := tls.LoadX509KeyPair(cert, key)
	if err != nil {
		return err
	}
	pem, err := os.ReadFile(root)
	if err != nil {
		return err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		return fmt.Errorf("invalid test CA")
	}
	config := &tls.Config{MinVersion: version, MaxVersion: version, Certificates: []tls.Certificate{pair}, RootCAs: roots, ServerName: "localhost", CurvePreferences: []tls.CurveID{group}, ClientSessionCache: tls.NewLRUClientSessionCache(4)}
	if paceIsServer && version == tls.VersionTLS12 {
		// ECDSA certificates and the ephemeral ECDHE share can use different groups.
		for _, curve := range []tls.CurveID{tls.CurveP256, tls.CurveP384} {
			if curve != group {
				config.CurvePreferences = append(config.CurvePreferences, curve)
			}
		}
	}
	if version == tls.VersionTLS12 {
		config.CipherSuites = []uint16{cipher}
	}
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer listener.Close()
	deadline := time.Now().Add(10 * time.Second)
	if err := listener.(*net.TCPListener).SetDeadline(deadline); err != nil {
		return err
	}
	args := []string{"-port", strconv.Itoa(listener.Addr().(*net.TCPAddr).Port), "-shim-id", "42"}
	rounds := 2
	if clientAuth {
		rounds = 1
		config.ClientAuth = tls.RequireAndVerifyClientCert
		config.ClientCAs = x509.NewCertPool()
		clientCA, err := os.ReadFile(filepath.Join(fixtures, "client-ca.pem"))
		if err != nil {
			return err
		}
		if !config.ClientCAs.AppendCertsFromPEM(clientCA) {
			return fmt.Errorf("invalid test client CA")
		}
		args = append(args, "-cert-file", filepath.Join(fixtures, "client-ecdsa.pem"), "-key-file", filepath.Join(fixtures, "client-ecdsa-key.pem"))
	} else {
		args = append(args, "-resume-count", "1")
	}
	if paceIsServer {
		args = append(args, "-server", "-cert-file", cert, "-key-file", key)
	} else {
		args = append(args, "-verify-peer", "-trust-cert", root)
	}
	if paceIsServer || version == tls.VersionTLS13 {
		args = append(args, "-pace-group", strconv.Itoa(int(group)))
	}
	if version == tls.VersionTLS13 {
		args = append(args, "-pace-tls13-cipher", strconv.Itoa(int(cipher)))
	}
	if ech {
		key, err := ecdh.X25519().GenerateKey(rand.Reader)
		if err != nil {
			return err
		}
		vector := func(data []byte) []byte {
			return append(binary.BigEndian.AppendUint16(nil, uint16(len(data))), data...)
		}
		contents := []byte{1, 0, 0x20}
		contents = append(contents, vector(key.PublicKey().Bytes())...)
		contents = append(contents, 0, 4, 0, 1, 0, 1, 32, 14)
		contents = append(contents, []byte("public.example")...)
		contents = append(contents, 0, 0)
		entry := append([]byte{0xfe, 0x0d}, vector(contents)...)
		list := vector(entry)
		args = append(args, "-expect-ech-accept")
		enc := base64.StdEncoding.EncodeToString
		if paceIsServer {
			config.EncryptedClientHelloConfigList = list
			args = append(args, "-ech-server-config", enc(entry), "-ech-server-key", enc(key.Bytes()))
		} else {
			config.EncryptedClientHelloKeys = []tls.EncryptedClientHelloKey{{Config: entry, PrivateKey: key.Bytes(), SendAsRetry: true}}
			args = append(args, "-ech-config-list", enc(list))
		}
	}
	ctx, cancel := context.WithDeadline(context.Background(), deadline)
	defer cancel()
	cmd := exec.CommandContext(ctx, shim, args...)
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		return err
	}
	defer func() {
		if cmd.ProcessState == nil {
			cancel()
			_ = cmd.Wait()
		}
	}()
	for round := 0; round < rounds; round++ {
		socket, err := listener.Accept()
		if err != nil {
			return err
		}
		defer socket.Close()
		if err = socket.SetDeadline(deadline); err != nil {
			return err
		}
		var id uint64
		if err = binary.Read(socket, binary.LittleEndian, &id); err != nil || id != 42 {
			return fmt.Errorf("invalid shim prefix %d: %v", id, err)
		}
		var peer *tls.Conn
		if paceIsServer {
			peer = tls.Client(socket, config)
		} else {
			peer = tls.Server(socket, config)
		}
		if err = peer.Handshake(); err != nil {
			return err
		}
		state := peer.ConnectionState()
		if clientAuth && len(state.VerifiedChains) == 0 {
			return fmt.Errorf("missing verified client chain")
		}
		if state.CurveID != group || state.CipherSuite != cipher || state.ECHAccepted != ech || state.Version != version || state.DidResume != (round == 1) {
			return fmt.Errorf("round=%d negotiated version=%x suite=%x group=%v resumed=%t ECH=%t", round, state.Version, state.CipherSuite, state.CurveID, state.DidResume, state.ECHAccepted)
		}
		input := []byte{0, 0x31, 0xff}
		if _, err = peer.Write(input); err != nil {
			return err
		}
		if _, err = io.ReadFull(peer, input); err != nil {
			return err
		}
		if !bytes.Equal(input, []byte{0xff, 0xce, 0}) {
			return fmt.Errorf("wrong application reply")
		}
		if err = peer.Close(); err != nil {
			return err
		}
	}
	return cmd.Wait()
}

// Each certificate and private key lives only in the temporary loopback test directory.
func makeIdentity(dir string, signer crypto.Signer) error {
	now := time.Now()
	certificate := &x509.Certificate{SerialNumber: big.NewInt(1), DNSNames: []string{"localhost"},
		NotBefore: now.Add(-time.Hour), NotAfter: now.Add(time.Hour), BasicConstraintsValid: true,
		IsCA: true, KeyUsage: x509.KeyUsageDigitalSignature | x509.KeyUsageCertSign,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}}
	der, err := x509.CreateCertificate(rand.Reader, certificate, certificate, signer.Public(), signer)
	if err != nil {
		return err
	}
	private, err := x509.MarshalPKCS8PrivateKey(signer)
	if err != nil {
		return err
	}
	cert := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	for _, name := range []string{"ca.pem", "localhost.pem"} {
		if err = os.WriteFile(filepath.Join(dir, name), cert, 0600); err != nil {
			return err
		}
	}
	return os.WriteFile(filepath.Join(dir, "localhost-key.pem"), pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: private}), 0600)
}

func matrix(shim, fixtures string) error {
	dir, err := os.MkdirTemp("", "pace-tls-peer")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)
	rsaKey, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return err
	}
	p384, err := ecdsa.GenerateKey(elliptic.P384(), rand.Reader)
	if err != nil {
		return err
	}
	_, ed, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		return err
	}
	for _, identity := range []struct {
		name string
		key  crypto.Signer
	}{{"P256", nil}, {"RSA", rsaKey}, {"P384", p384}, {"Ed25519", ed}} {
		certs := fixtures
		if identity.key != nil {
			if err = makeIdentity(dir, identity.key); err != nil {
				return err
			}
			certs = dir
		}
		for _, version := range []uint16{tls.VersionTLS12, tls.VersionTLS13} {
			groups := []tls.CurveID{tls.X25519, tls.CurveP256, tls.CurveP384}
			echModes := []bool{false}
			suites := []uint16{tls.TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, tls.TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384, tls.TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256}
			if identity.name == "RSA" {
				suites = []uint16{tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, tls.TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, tls.TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256}
			}
			if version == tls.VersionTLS13 {
				groups = append(groups, tls.X25519MLKEM768)
				suites = []uint16{tls.TLS_AES_128_GCM_SHA256, tls.TLS_AES_256_GCM_SHA384, tls.TLS_CHACHA20_POLY1305_SHA256}
				echModes = append(echModes, true)
			}
			for _, group := range groups {
				for _, suite := range suites {
					for _, ech := range echModes {
						for _, server := range []bool{false, true} {
							label := fmt.Sprintf("identity=%s version=%x suite=%x group=%v ech=%t pace_server=%t", identity.name, version, suite, group, ech, server)
							if err = exchange(shim, certs, server, version, group, suite, ech, false); err != nil {
								return fmt.Errorf("%s: %w", label, err)
							}
							fmt.Printf("PASS %s full+resumed\n", label)
						}
					}
				}
			}
		}
	}
	for _, pair := range []struct{ version, cipher uint16 }{
		{tls.VersionTLS12, tls.TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256},
		{tls.VersionTLS13, tls.TLS_AES_128_GCM_SHA256},
	} {
		if err = exchange(shim, fixtures, false, pair.version, tls.X25519, pair.cipher, false, true); err != nil {
			return fmt.Errorf("client certificate version=%x: %w", pair.version, err)
		}
		fmt.Printf("PASS verified PACE client certificate version=%x\n", pair.version)
	}
	return nil
}
func main() {
	if len(os.Args) != 3 {
		fmt.Fprintln(os.Stderr, "usage: go_tls_peer <shim> <fixtures>")
		os.Exit(2)
	}
	if err := matrix(os.Args[1], os.Args[2]); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

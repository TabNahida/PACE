// Loopback-only HTTP traffic for the paced feature experiments. This program
// uses only the Go standard library. It never follows redirects or uses a proxy.
package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"runtime"
	"strconv"
	"sync/atomic"
	"time"
)

var (
	origin               = flag.Bool("origin", false, "run an HTTP/1.1 origin")
	port                 = flag.Int("port", 0, "loopback port")
	size                 = flag.Int("bytes", 4096, "number of response bytes")
	upload               = flag.Int("upload", 0, "upload bytes per POST, zero for GET")
	protocol             = flag.String("protocol", "http", "http, https or h2")
	ca                   = flag.String("ca", "", "PEM root for localhost")
	connections          = flag.Int("connections", 8, "persistent connections per process")
	streams              = flag.Int("streams", 1, "parallel requests per connection")
	seconds              = flag.Int("seconds", 30, "scheduled duration")
	period               = flag.Int("period-ms", 8, "interval between requests per stream")
	slow                 = flag.Int("read-delay-ms", 0, "delay between 16 KiB reads")
	version              = flag.Bool("version", false, "report Go runtime version")
	dials                atomic.Int64
	payload, requestBody []byte
)

func serve(addr string) error {
	type connectionKey struct{}
	var requests, used atomic.Uint64
	mux := http.NewServeMux()
	mux.HandleFunc("/count", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprint(w, requests.Load(), " ", used.Load())
	})
	mux.HandleFunc("/data.bin", func(w http.ResponseWriter, r *http.Request) {
		method := "GET"
		if *upload > 0 {
			method = "POST"
		}
		body, err := io.ReadAll(io.LimitReader(r.Body, int64(len(requestBody))+1))
		if err != nil || r.Proto != "HTTP/1.1" || r.RequestURI != "/data.bin" || r.Method != method || !bytes.Equal(body, requestBody) {
			http.Error(w, "wrong request", 400)
			return
		}
		// Readiness and counter probes do not count as upstream connections.
		if !r.Context().Value(connectionKey{}).(*atomic.Bool).Swap(true) {
			used.Add(1)
		}
		requests.Add(1)
		w.Header().Set("Content-Type", "application/octet-stream")
		w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
		w.Header().Set("Cache-Control", "public, max-age=60")
		w.Write(payload)
	})
	server := &http.Server{Addr: addr, Handler: mux, ReadTimeout: 15 * time.Second, WriteTimeout: 15 * time.Second,
		IdleTimeout: 90 * time.Second,
		ConnContext: func(ctx context.Context, _ net.Conn) context.Context {
			return context.WithValue(ctx, connectionKey{}, new(atomic.Bool))
		}}
	return server.ListenAndServe()
}

func transport(addr string, roots *x509.CertPool) *http.Transport {
	t := &http.Transport{
		MaxConnsPerHost: 1, MaxIdleConns: 1, MaxIdleConnsPerHost: 1, IdleConnTimeout: 90 * time.Second,
		ForceAttemptHTTP2: *protocol == "h2", DisableCompression: true,
		DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
			d := net.Dialer{Timeout: 5 * time.Second}
			c, err := d.DialContext(ctx, "tcp4", addr)
			if err != nil {
				return nil, err
			}
			dials.Add(1)
			if *slow > 0 {
				if err = c.(*net.TCPConn).SetReadBuffer(32768); err != nil {
					c.Close()
					return nil, err
				}
			}
			return c, nil
		},
	}
	if *protocol != "http" {
		t.TLSClientConfig = &tls.Config{ServerName: "localhost", RootCAs: roots,
			MinVersion: tls.VersionTLS13, MaxVersion: tls.VersionTLS13}
	}
	if *protocol != "h2" {
		t.TLSNextProto = make(map[string]func(string, *tls.Conn) http.RoundTripper)
	}
	return t
}

func exchange(t *http.Transport, buf []byte) error {
	method, url := "GET", "http://localhost/data.bin"
	if *protocol != "http" {
		url = "https://localhost/data.bin"
	}
	var body io.Reader
	if len(requestBody) != 0 {
		method, body = "POST", bytes.NewReader(requestBody)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, method, url, body)
	if err != nil {
		return err
	}
	res, err := t.RoundTrip(req)
	if err != nil {
		return err
	}
	defer res.Body.Close()
	major := 1
	if *protocol == "h2" {
		major = 2
	}
	if res.StatusCode != 200 || res.ProtoMajor != major || (major == 1 && res.ProtoMinor != 1) {
		return fmt.Errorf("unexpected response %s %s", res.Proto, res.Status)
	}
	if *protocol != "http" && (res.TLS == nil || res.TLS.Version != tls.VersionTLS13 || len(res.TLS.VerifiedChains) == 0) {
		return fmt.Errorf("TLS 1.3 with verified chain required")
	}
	chunk := len(buf)
	if *slow > 0 {
		chunk = 16384
	}
	for off := 0; off < len(buf); off += chunk {
		if off != 0 {
			time.Sleep(time.Duration(*slow) * time.Millisecond)
		}
		end := off + chunk
		if end > len(buf) {
			end = len(buf)
		}
		if _, err = io.ReadFull(res.Body, buf[off:end]); err != nil {
			return err
		}
	}
	var extra [1]byte
	if n, err := io.ReadFull(res.Body, extra[:]); n != 0 || err != io.EOF || !bytes.Equal(buf, payload) {
		return fmt.Errorf("invalid response payload")
	}
	return nil
}

type result struct {
	Count     int64           `json:"completed"`
	Dials     int64           `json:"dials"`
	Elapsed   float64         `json:"seconds"`
	Service   map[int64]int64 `json:"service_us"`
	Scheduled map[int64]int64 `json:"scheduled_us"`
}

func barrier(message, expected string) {
	fmt.Println(message)
	var b [1]byte
	if _, err := io.ReadFull(os.Stdin, b[:]); err != nil || string(b[:]) != expected {
		log.Fatal("measurement barrier failed")
	}
}

func load(addr string) error {
	roots := x509.NewCertPool()
	if *protocol != "http" {
		pem, err := os.ReadFile(*ca)
		if err != nil || !roots.AppendCertsFromPEM(pem) {
			return fmt.Errorf("provide the test CA")
		}
	}
	lanes := *connections * *streams
	spacing := time.Duration(*period) * time.Millisecond
	duration := time.Duration(*seconds) * time.Second
	if duration%spacing != 0 {
		return fmt.Errorf("duration must contain a whole number of periods")
	}
	ready, done := make(chan struct{}, lanes), make(chan result, lanes)
	begin := make(chan struct{})
	var start time.Time
	for c := 0; c < *connections; c++ {
		tr := transport(addr, roots)
		defer tr.CloseIdleConnections()
		for j := 0; j < *streams; j++ {
			go func(i int) {
				buf := make([]byte, len(payload))
				if err := exchange(tr, buf); err != nil {
					log.Fatal("warmup: ", err)
				}
				ready <- struct{}{}
				row := result{Service: map[int64]int64{}, Scheduled: map[int64]int64{}}
				<-begin
				// Fixed deadlines include late dispatch. Never skip an overdue request.
				// Streams on one HTTP/2 connection start together to exercise multiplexing.
				offset := spacing * time.Duration(i) / time.Duration(*connections)
				for due := start.Add(offset); due.Before(start.Add(duration)); due = due.Add(spacing) {
					time.Sleep(time.Until(due))
					actual := time.Now()
					if err := exchange(tr, buf); err != nil {
						log.Fatal("measured request: ", err)
					}
					end := time.Now()
					row.Service[end.Sub(actual).Microseconds()]++
					row.Scheduled[end.Sub(due).Microseconds()]++
					row.Count++
				}
				done <- row
			}(c)
		}
	}
	for i := 0; i < lanes; i++ {
		<-ready
	}
	if dials.Load() != int64(*connections) {
		return fmt.Errorf("warmup opened %d sockets", dials.Load())
	}
	barrier("READY", "G")
	start = time.Now()
	close(begin)
	all := result{Service: map[int64]int64{}, Scheduled: map[int64]int64{}}
	for i := 0; i < lanes; i++ {
		r := <-done
		all.Count += r.Count
		for k, v := range r.Service {
			all.Service[k] += v
		}
		for k, v := range r.Scheduled {
			all.Scheduled[k] += v
		}
	}
	time.Sleep(time.Until(start.Add(duration)))
	all.Elapsed = time.Since(start).Seconds()
	all.Dials = dials.Load()
	barrier("MEASURED", "F")
	return json.NewEncoder(os.Stdout).Encode(all)
}

func main() {
	flag.Parse()
	if *version {
		fmt.Println(runtime.Version())
		return
	}
	if *port < 1 || *port > 65535 || *size < 1 || *size > 8<<20 || *upload < 0 || *upload > 1<<20 ||
		*connections < 1 || *connections > 512 || *streams < 1 || *streams > 16 || *period <= 0 || *seconds <= 0 || *slow < 0 ||
		(*protocol != "http" && *protocol != "https" && *protocol != "h2") || (*protocol != "h2" && *streams != 1) {
		log.Fatal("invalid workload")
	}
	payload = bytes.Repeat([]byte("x"), *size)
	requestBody = bytes.Repeat([]byte("u"), *upload)
	addr := "127.0.0.1:" + strconv.Itoa(*port)
	if *origin {
		log.Fatal(serve(addr))
	}
	if err := load(addr); err != nil {
		log.Fatal(err)
	}
}

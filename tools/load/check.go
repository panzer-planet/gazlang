// Checks every answer a gaz server gives under load, where wrk only counts them.
//
//	go run tools/load/check.go -addr 127.0.0.1:8080 [-tls] [-conns 16] [-duration 10s] [-seed 1]
//	go run tools/load/check.go -addr 127.0.0.1:8080 -hold 1000 -duration 30s
//
// Against tools/load/server.gaz's /echo, whose body is the method, the target and the request's
// body, so each request carries its own id and an answer that went to the wrong client, out of
// order or cut short shows. Each connection mixes single GETs, pipelined GETs, POSTs with a
// Content-Length, chunked POSTs, Expect: 100-continue, heads over the server's cap (431) and
// reconnects. It exits 1 on any wrong answer or error.
//
// Two closes are the protocol's, not the server's fault, and are counted apart rather than failed:
// an idle connection closed just as its next request went out (HTTP/1.1 can't stop a client
// sending), and pipelined requests behind a response saying Connection: close. A dial that finds
// no local port free is this machine's (a port waits in TIME_WAIT after a close) and is counted
// apart too.
//
// -hold N opens N keep-alive connections and keeps them idle in the server's table for the
// duration, each asking for / every few seconds so the idle timeout doesn't close it, for wrk to
// measure the server with a full table. It says so on standard error as soon as one is closed,
// since whoever started it may stop it before the duration is up.
package main

import (
	"bufio"
	"bytes"
	"crypto/tls"
	"errors"
	"flag"
	"fmt"
	"io"
	"math/rand"
	"net"
	"net/http"
	"os"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	opTimeout = 10 * time.Second
	maxBody   = 64 * 1024
	// Over the server's MAX_HEAD (64KB), so the head is refused with a 431
	bigHeader = 70 * 1024
	// Under the server's default idle_timeout of 5 seconds
	holdPing = 2 * time.Second
	// How many failures are printed in full
	shownFailures = 10
)

var (
	addr     = flag.String("addr", "127.0.0.1:8080", "the server")
	useTLS   = flag.Bool("tls", false, "speak TLS (the certificate isn't verified)")
	conns    = flag.Int("conns", 16, "connections at once")
	duration = flag.Duration("duration", 10*time.Second, "how long to run")
	seed     = flag.Int64("seed", 1, "seeds each connection's choices")
	hold     = flag.Int("hold", 0, "only hold this many idle keep-alive connections")
)

// What a run counted, shared by every connection
type tally struct {
	ok, wrong, errors, races, cut, reconnects, noPorts atomic.Int64
	mu                                                 sync.Mutex
	shown                                              int
}

func (t *tally) fail(counter *atomic.Int64, format string, args ...any) {
	counter.Add(1)
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.shown < shownFailures {
		t.shown++
		fmt.Fprintf(os.Stderr, "FAIL "+format+"\n", args...)
	}
}

var nextID atomic.Int64

// A connection and what has been answered on it
type client struct {
	conn     net.Conn
	reader   *bufio.Reader
	answered int
}

func dial() (*client, error) {
	var conn net.Conn
	var err error
	if *useTLS {
		conn, err = tls.DialWithDialer(&net.Dialer{Timeout: opTimeout}, "tcp", *addr, &tls.Config{InsecureSkipVerify: true})
	} else {
		conn, err = net.DialTimeout("tcp", *addr, opTimeout)
	}
	if err != nil {
		return nil, err
	}
	return &client{conn: conn, reader: bufio.NewReader(conn)}, nil
}

func (c *client) close() {
	c.conn.Close()
}

func (c *client) write(data []byte) error {
	c.conn.SetDeadline(time.Now().Add(opTimeout))
	_, err := c.conn.Write(data)
	return err
}

// Reads one response and its whole body
func (c *client) read(method string) (*http.Response, []byte, error) {
	c.conn.SetDeadline(time.Now().Add(opTimeout))
	response, err := http.ReadResponse(c.reader, &http.Request{Method: method})
	if err != nil {
		return nil, nil, err
	}
	body, err := io.ReadAll(response.Body)
	response.Body.Close()
	if err != nil {
		return nil, nil, err
	}
	return response, body, nil
}

// A closed connection, as opposed to a timeout or a malformed answer
func isClosed(err error) bool {
	return errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) ||
		errors.Is(err, syscall.ECONNRESET) || errors.Is(err, syscall.EPIPE)
}

func echoTarget() string {
	return fmt.Sprintf("/echo?id=%d", nextID.Add(1))
}

func expected(method, target string, body []byte) []byte {
	return append([]byte(method+"\n"+target+"\n"), body...)
}

func head(method, target string, headers ...string) string {
	var b strings.Builder
	b.WriteString(method + " " + target + " HTTP/1.1\r\nHost: load\r\n")
	for _, header := range headers {
		b.WriteString(header + "\r\n")
	}
	b.WriteString("\r\n")
	return b.String()
}

func randomBody(r *rand.Rand) []byte {
	body := make([]byte, r.Intn(maxBody+1))
	r.Read(body)
	return body
}

// One connection's work until the deadline: a request shape at a time, a new connection when the
// last one ended
type runner struct {
	r      *rand.Rand
	t      *tally
	client *client
}

func (w *runner) run(until time.Time) {
	for time.Now().Before(until) {
		if w.client == nil {
			c, err := dial()
			if errors.Is(err, syscall.EADDRNOTAVAIL) {
				// This machine's, not the server's: every local port is in use or still in TIME_WAIT
				w.t.noPorts.Add(1)
				time.Sleep(100 * time.Millisecond)
				continue
			}
			if err != nil {
				w.t.fail(&w.t.errors, "dial: %v", err)
				time.Sleep(100 * time.Millisecond)
				continue
			}
			w.client = c
			w.t.reconnects.Add(1)
		}
		if !w.step() {
			w.client.close()
			w.client = nil
		}
	}
	if w.client != nil {
		w.client.close()
	}
}

// One request shape; false when the connection is done with
func (w *runner) step() bool {
	switch n := w.r.Intn(100); {
	case n < 50:
		return w.pipeline(1)
	case n < 65:
		return w.pipeline(2 + w.r.Intn(7))
	case n < 80:
		return w.post(false)
	case n < 88:
		return w.post(true)
	case n < 93:
		return w.expectContinue()
	case n < 97:
		return w.tooBig()
	default:
		return false
	}
}

// A failure to write or read the first answer on a connection that has answered before is the
// idle close racing the request; anything else is the server's
func (w *runner) lost(err error, what string) bool {
	if w.client.answered > 0 && isClosed(err) {
		w.t.races.Add(1)
	} else {
		w.t.fail(&w.t.errors, "%s: %v (after %d answers on the connection)", what, err, w.client.answered)
	}
	return false
}

// Checks an answer; false when the connection ends with it
func (w *runner) check(response *http.Response, body []byte, method, target string, sent []byte) bool {
	want := expected(method, target, sent)
	if response.StatusCode != 200 || !bytes.Equal(body, want) {
		w.t.fail(&w.t.wrong, "%s %s: got %d %q, want 200 %q", method, target, response.StatusCode, clip(body), clip(want))
		return false
	}
	w.t.ok.Add(1)
	w.client.answered++
	return !response.Close
}

func clip(b []byte) []byte {
	if len(b) > 80 {
		return append(b[:80:80], "..."...)
	}
	return b
}

func (w *runner) pipeline(count int) bool {
	targets := make([]string, count)
	var requests strings.Builder
	for i := range targets {
		targets[i] = echoTarget()
		requests.WriteString(head("GET", targets[i]))
	}
	if err := w.client.write([]byte(requests.String())); err != nil {
		return w.lost(err, "write "+targets[0])
	}
	for i, target := range targets {
		response, body, err := w.client.read("GET")
		if err != nil {
			if i == 0 {
				return w.lost(err, "read "+target)
			}
			w.t.fail(&w.t.errors, "read pipelined %s (%d of %d): %v", target, i+1, count, err)
			return false
		}
		if !w.check(response, body, "GET", target, nil) {
			if response.Close {
				w.t.cut.Add(int64(count - i - 1))
			}
			return false
		}
	}
	return true
}

func (w *runner) post(chunked bool) bool {
	target := echoTarget()
	body := randomBody(w.r)
	var request []byte
	if chunked {
		request = []byte(head("POST", target, "Transfer-Encoding: chunked"))
		for rest := body; len(rest) > 0; {
			size := min(len(rest), 1+w.r.Intn(8192))
			request = fmt.Appendf(request, "%x\r\n", size)
			request = append(request, rest[:size]...)
			request = append(request, "\r\n"...)
			rest = rest[size:]
		}
		request = append(request, "0\r\n\r\n"...)
	} else {
		request = append([]byte(head("POST", target, fmt.Sprintf("Content-Length: %d", len(body)))), body...)
	}
	if err := w.client.write(request); err != nil {
		return w.lost(err, "write "+target)
	}
	response, answer, err := w.client.read("POST")
	if err != nil {
		return w.lost(err, "read "+target)
	}
	return w.check(response, answer, "POST", target, body)
}

func (w *runner) expectContinue() bool {
	target := echoTarget()
	body := randomBody(w.r)
	request := head("POST", target, "Expect: 100-continue", fmt.Sprintf("Content-Length: %d", len(body)))
	if err := w.client.write([]byte(request)); err != nil {
		return w.lost(err, "write "+target)
	}
	response, answer, err := w.client.read("POST")
	if err != nil {
		return w.lost(err, "read 100 for "+target)
	}
	// An empty body has nothing to continue to, so the answer may come at once
	if len(body) == 0 && response.StatusCode != 100 {
		return w.check(response, answer, "POST", target, body)
	}
	if response.StatusCode != 100 {
		w.t.fail(&w.t.wrong, "POST %s with Expect: got %d, want 100", target, response.StatusCode)
		return false
	}
	if err := w.client.write(body); err != nil {
		w.t.fail(&w.t.errors, "write body after 100 for %s: %v", target, err)
		return false
	}
	response, answer, err = w.client.read("POST")
	if err != nil {
		w.t.fail(&w.t.errors, "read %s after 100: %v", target, err)
		return false
	}
	return w.check(response, answer, "POST", target, body)
}

// A head over the cap must be refused with a 431, and the connection closed after it
func (w *runner) tooBig() bool {
	target := echoTarget()
	request := head("GET", target, "X-Big: "+strings.Repeat("a", bigHeader))
	// The server may refuse and close before it has read the whole head, so a write that fails
	// is fine as long as the 431 can still be read
	writeErr := w.client.write([]byte(request))
	response, _, err := w.client.read("GET")
	if err != nil {
		if writeErr != nil && w.client.answered > 0 && isClosed(writeErr) {
			w.t.races.Add(1)
			return false
		}
		return w.lost(err, "read 431 for "+target)
	}
	if response.StatusCode != 431 {
		w.t.fail(&w.t.wrong, "GET %s with a %d byte header: got %d, want 431", target, bigHeader, response.StatusCode)
		return false
	}
	w.t.ok.Add(1)
	return false
}

func check() int {
	t := &tally{}
	until := time.Now().Add(*duration)
	started := time.Now()
	var group sync.WaitGroup
	for i := range *conns {
		group.Add(1)
		go func() {
			defer group.Done()
			w := &runner{r: rand.New(rand.NewSource(*seed + int64(i))), t: t}
			w.run(until)
		}()
	}
	group.Wait()
	seconds := time.Since(started).Seconds()
	fmt.Printf("%d answers checked in %.1fs (%.0f a second), %d connections opened\n",
		t.ok.Load(), seconds, float64(t.ok.Load())/seconds, t.reconnects.Load())
	fmt.Printf("wrong %d, errors %d; idle-close races %d, pipelined behind a close %d\n",
		t.wrong.Load(), t.errors.Load(), t.races.Load(), t.cut.Load())
	if t.noPorts.Load() > 0 {
		fmt.Printf("%d dials found no local port free\n", t.noPorts.Load())
	}
	if t.wrong.Load()+t.errors.Load() > 0 {
		return 1
	}
	return 0
}

// Holds -hold connections idle until the duration is up, each asking for / every holdPing on its
// own, so that how long the others' answers take can't keep one waiting past the idle timeout
func holdIdle() int {
	clients := make([]*client, 0, *hold)
	for range *hold {
		c, err := dial()
		if err != nil {
			fmt.Fprintf(os.Stderr, "dial after %d connections: %v\n", len(clients), err)
			return 1
		}
		clients = append(clients, c)
	}
	fmt.Printf("holding %d connections\n", len(clients))
	until := time.Now().Add(*duration)
	var failed atomic.Int64
	var group sync.WaitGroup
	for i, c := range clients {
		group.Add(1)
		go func() {
			defer group.Done()
			// Spread over the interval, so the asking is even
			time.Sleep(holdPing * time.Duration(i) / time.Duration(len(clients)))
			for time.Now().Before(until) {
				asked := time.Now()
				err := c.write([]byte(head("GET", "/")))
				if err == nil {
					_, _, err = c.read("GET")
				}
				if err != nil {
					failed.Add(1)
					fmt.Fprintf(os.Stderr, "FAIL a held connection was closed: %v (%.1fs after it was asked)\n", err, time.Since(asked).Seconds())
					return
				}
				time.Sleep(min(holdPing, time.Until(until)))
			}
		}()
	}
	group.Wait()
	if failed.Load() > 0 {
		return 1
	}
	return 0
}

func main() {
	flag.Parse()
	if *hold > 0 {
		os.Exit(holdIdle())
	}
	os.Exit(check())
}

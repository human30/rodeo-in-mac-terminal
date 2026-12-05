package main

import (
	"bytes"
	"context"
	"encoding/base64"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"os/signal"
	"runtime"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/creack/pty"
	"golang.org/x/sys/unix"
	"golang.org/x/term"
)

const (
	// 디코딩 전 OSC 52 본문(선택자 + Base64) 최대 크기. 디코딩된 원문 기준 약 3 MiB.
	maxOsc52BodyBytes = 4 * 1024 * 1024
	pbcopyTimeout     = 2 * time.Second
	maxStderrCapture  = 512
)

var (
	oscIntro       = []byte{0x1b, ']'}
	osc52Head      = []byte("52;")
	newlineReplace = strings.NewReplacer("\r", " ", "\n", " ")
)

type parseState uint8

const (
	stateNormal parseState = iota
	stateESC
	stateOSCHead
	stateOSC52Body
	stateOSC52ESC
)

type osc52Filter struct {
	state    parseState
	oscHead  []byte
	payload  []byte
	overflow bool
	out      []byte
	onCopy   func([]byte)
}

func newOsc52Filter(onCopy func([]byte)) *osc52Filter {
	return &osc52Filter{
		oscHead: make([]byte, 0, 4),
		payload: make([]byte, 0, 4096),
		out:     make([]byte, 0, 65536),
		onCopy:  onCopy,
	}
}

func (f *osc52Filter) Feed(data []byte) []byte {
	if len(data) == 0 {
		return nil
	}

	// 일반 상태에서 ESC ]가 없고 마지막 바이트가 ESC가 아니면 원본 슬라이스를 그대로 반환
	if f.state == stateNormal && bytes.Index(data, oscIntro) == -1 && data[len(data)-1] != 0x1b {
		return data
	}

	f.out = f.out[:0]
	n := len(data)
	i := 0

	for i < n {
		switch f.state {
		case stateNormal:
			idx := bytes.Index(data[i:], oscIntro)
			if idx == -1 {
				if data[n-1] == 0x1b {
					f.out = append(f.out, data[i:n-1]...)
					f.state = stateESC
				} else {
					f.out = append(f.out, data[i:]...)
				}
				i = n
				continue
			}
			if idx > 0 {
				f.out = append(f.out, data[i:i+idx]...)
			}
			f.oscHead = f.oscHead[:0]
			f.state = stateOSCHead
			i += idx + 2

		case stateESC:
			b := data[i]
			i++
			switch b {
			case ']':
				f.oscHead = f.oscHead[:0]
				f.state = stateOSCHead
			case 0x1b:
				f.out = append(f.out, 0x1b)
			default:
				f.out = append(f.out, 0x1b, b)
				f.state = stateNormal
			}

		case stateOSCHead:
			b := data[i]
			i++
			f.oscHead = append(f.oscHead, b)
			if bytes.HasPrefix(osc52Head, f.oscHead) {
				if len(f.oscHead) == len(osc52Head) {
					f.payload = f.payload[:0]
					f.overflow = false
					f.state = stateOSC52Body
				}
				continue
			}
			f.out = append(f.out, 0x1b, ']')
			if b == 0x1b {
				f.out = append(f.out, f.oscHead[:len(f.oscHead)-1]...)
				f.oscHead = f.oscHead[:0]
				f.state = stateESC
			} else {
				f.out = append(f.out, f.oscHead...)
				f.oscHead = f.oscHead[:0]
				f.state = stateNormal
			}

		case stateOSC52Body:
			belIdx := bytes.IndexByte(data[i:], 0x07)
			escIdx := bytes.IndexByte(data[i:], 0x1b)

			if belIdx != -1 && (escIdx == -1 || belIdx < escIdx) {
				f.appendPayload(data[i : i+belIdx])
				f.finishOsc52()
				i += belIdx + 1
				f.state = stateNormal
			} else if escIdx != -1 {
				f.appendPayload(data[i : i+escIdx])
				i += escIdx + 1
				f.state = stateOSC52ESC
			} else {
				f.appendPayload(data[i:])
				i = n
			}

		case stateOSC52ESC:
			b := data[i]
			i++
			if b == '\\' {
				f.finishOsc52()
				f.state = stateNormal
				continue
			}
			f.payload = f.payload[:0]
			f.overflow = false
			if b == 0x1b {
				f.state = stateESC
			} else {
				f.out = append(f.out, 0x1b, b)
				f.state = stateNormal
			}
		}
	}

	return f.out
}

func (f *osc52Filter) Flush() []byte {
	f.out = f.out[:0]
	switch f.state {
	case stateESC:
		f.out = append(f.out, 0x1b)
	case stateOSCHead:
		f.out = append(f.out, 0x1b, ']')
		f.out = append(f.out, f.oscHead...)
		f.oscHead = f.oscHead[:0]
	default:
		f.payload = f.payload[:0]
		f.overflow = false
	}
	f.state = stateNormal
	return f.out
}

func (f *osc52Filter) appendPayload(chunk []byte) {
	if f.overflow {
		return
	}
	if len(f.payload)+len(chunk) > maxOsc52BodyBytes {
		f.payload = f.payload[:0]
		f.overflow = true
		return
	}
	f.payload = append(f.payload, chunk...)
}

func (f *osc52Filter) finishOsc52() {
	if f.overflow {
		f.payload = f.payload[:0]
		f.overflow = false
		return
	}

	sep := bytes.IndexByte(f.payload, ';')
	if sep == -1 {
		f.payload = f.payload[:0]
		return
	}

	raw := bytes.TrimSpace(f.payload[sep+1:])
	f.payload = f.payload[:0]
	if len(raw) == 0 || bytes.Equal(raw, []byte("?")) {
		return
	}

	cleaned := make([]byte, 0, len(raw))
	for _, b := range raw {
		switch b {
		case ' ', '\t', '\r', '\n', '=':
			continue
		default:
			cleaned = append(cleaned, b)
		}
	}

	decoded, err := base64.RawStdEncoding.DecodeString(string(cleaned))
	if err != nil {
		return
	}
	f.onCopy(decoded)
}

type limitedBuffer struct {
	buf bytes.Buffer
	max int
}

func (l *limitedBuffer) Write(p []byte) (int, error) {
	total := len(p)
	rem := l.max - l.buf.Len()
	if rem > 0 {
		if len(p) > rem {
			p = p[:rem]
		}
		_, _ = l.buf.Write(p)
	}
	return total, nil
}

type clipboardWorker struct {
	ch        chan []byte
	done      chan struct{}
	pbcopyBin string
	debugLog  string

	mu        sync.Mutex
	failCount int
	lastErr   string
}

func newClipboardWorker(pbcopyBin, debugLog string) *clipboardWorker {
	w := &clipboardWorker{
		ch:        make(chan []byte, 1),
		done:      make(chan struct{}),
		pbcopyBin: pbcopyBin,
		debugLog:  debugLog,
	}
	go w.loop()
	return w
}

// Enqueue는 대기열에 최신 요청 하나만 유지한다. 이미 실행 중인 복사는 취소하지 않는다.
func (w *clipboardWorker) Enqueue(data []byte) {
	for {
		select {
		case w.ch <- data:
			return
		default:
			select {
			case <-w.ch:
			default:
			}
		}
	}
}

func (w *clipboardWorker) Close() (int, string) {
	close(w.ch)
	<-w.done
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.failCount, w.lastErr
}

func (w *clipboardWorker) recordFailure(reason string) {
	w.mu.Lock()
	w.failCount++
	w.lastErr = reason
	w.mu.Unlock()
}

func buildPbcopyEnv(base []string) []string {
	env := make([]string, 0, len(base)+2)
	hasLang := false
	for _, kv := range base {
		// LC_ALL이 남아 있으면 LC_CTYPE=UTF-8을 덮어쓰므로 제거
		if strings.HasPrefix(kv, "LC_ALL=") || strings.HasPrefix(kv, "LC_CTYPE=") {
			continue
		}
		if strings.HasPrefix(kv, "LANG=") && len(kv) > len("LANG=") {
			hasLang = true
		}
		env = append(env, kv)
	}
	if !hasLang {
		env = append(env, "LANG=en_US.UTF-8")
	}
	env = append(env, "LC_CTYPE=UTF-8")
	return env
}

func sanitizeLogField(s string) string {
	valid := strings.ToValidUTF8(s, "\uFFFD")
	return strings.TrimSpace(newlineReplace.Replace(valid))
}

func (w *clipboardWorker) loop() {
	defer close(w.done)
	env := buildPbcopyEnv(os.Environ())

	for data := range w.ch {
		ctx, cancel := context.WithTimeout(context.Background(), pbcopyTimeout)
		cmd := exec.CommandContext(ctx, w.pbcopyBin)
		cmd.Env = env
		cmd.Stdin = bytes.NewReader(data)
		stderrBuf := &limitedBuffer{max: maxStderrCapture}
		cmd.Stderr = stderrBuf

		runErr := cmd.Run()
		ctxErr := ctx.Err()
		cancel()

		stderrMsg := sanitizeLogField(stderrBuf.buf.String())

		switch {
		case runErr == nil:
			w.writeDebug(fmt.Sprintf("status=ok bytes=%d", len(data)))
		case errors.Is(ctxErr, context.DeadlineExceeded):
			reason := fmt.Sprintf("timeout after %s", pbcopyTimeout)
			if stderrMsg != "" {
				reason += " (" + stderrMsg + ")"
			}
			w.recordFailure(reason)
			if stderrMsg != "" {
				w.writeDebug(fmt.Sprintf("status=timeout bytes=%d timeout=%s stderr=%q", len(data), pbcopyTimeout, stderrMsg))
			} else {
				w.writeDebug(fmt.Sprintf("status=timeout bytes=%d timeout=%s", len(data), pbcopyTimeout))
			}
		default:
			errStr := sanitizeLogField(runErr.Error())
			reason := errStr
			if stderrMsg != "" {
				reason += ": " + stderrMsg
			}
			w.recordFailure(reason)
			if stderrMsg != "" {
				w.writeDebug(fmt.Sprintf("status=failed bytes=%d error=%q stderr=%q", len(data), errStr, stderrMsg))
			} else {
				w.writeDebug(fmt.Sprintf("status=failed bytes=%d error=%q", len(data), errStr))
			}
		}
	}
}

func (w *clipboardWorker) writeDebug(line string) {
	if w.debugLog == "" {
		return
	}
	f, err := os.OpenFile(w.debugLog, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		return
	}
	defer f.Close()
	_, _ = fmt.Fprintf(f, "%s %s\n", time.Now().Format(time.RFC3339), line)
}

type wakePipe struct {
	r         *os.File
	w         *os.File
	ch        chan struct{}
	trigOnce  sync.Once
	closeOnce sync.Once
}

func newWakePipe() (*wakePipe, error) {
	r, w, err := os.Pipe()
	if err != nil {
		return nil, err
	}
	return &wakePipe{
		r:  r,
		w:  w,
		ch: make(chan struct{}),
	}, nil
}

func (wp *wakePipe) Trigger() {
	wp.trigOnce.Do(func() {
		close(wp.ch)
		_ = wp.w.Close()
	})
}

func (wp *wakePipe) CloseAll() {
	wp.Trigger()
	wp.closeOnce.Do(func() {
		runtime.KeepAlive(wp.r)
		_ = wp.r.Close()
	})
}

type stdoutWriteError struct {
	err error
}

func (e *stdoutWriteError) Error() string {
	return fmt.Sprintf("표준 출력 쓰기 실패: %v", e.err)
}

func (e *stdoutWriteError) Unwrap() error {
	return e.err
}

func setMasterNonblock(fd int) error {
	flags, err := unix.FcntlInt(uintptr(fd), unix.F_GETFL, 0)
	if err != nil {
		return err
	}
	if _, err := unix.FcntlInt(uintptr(fd), unix.F_SETFL, flags|unix.O_NONBLOCK); err != nil {
		if errors.Is(err, unix.ENOTTY) {
			if after, gErr := unix.FcntlInt(uintptr(fd), unix.F_GETFL, 0); gErr == nil && after&unix.O_NONBLOCK != 0 {
				return nil
			}
		}
		return err
	}
	return nil
}

func readPtyLoop(ptmxFd int, wake *wakePipe, filter *osc52Filter, out io.Writer) error {
	buf := make([]byte, 65536)
	wakeFd := int32(wake.r.Fd())
	pollFds := []unix.PollFd{
		{Fd: int32(ptmxFd), Events: unix.POLLIN},
		{Fd: wakeFd, Events: unix.POLLIN},
	}

	for {
		select {
		case <-wake.ch:
			return nil
		default:
		}

		pollFds[0].Revents = 0
		pollFds[1].Revents = 0
		_, err := unix.Poll(pollFds, -1)
		if err != nil {
			if errors.Is(err, unix.EINTR) {
				continue
			}
			return fmt.Errorf("PTY poll 오류: %w", err)
		}

		if pollFds[1].Revents&(unix.POLLIN|unix.POLLHUP|unix.POLLERR|unix.POLLNVAL) != 0 {
			return nil
		}

		revents := pollFds[0].Revents
		if revents&(unix.POLLIN|unix.POLLHUP|unix.POLLERR|unix.POLLNVAL) == 0 {
			continue
		}
		if revents&unix.POLLNVAL != 0 {
			return nil
		}

		n, rErr := unix.Read(ptmxFd, buf)
		if n > 0 {
			filtered := filter.Feed(buf[:n])
			if len(filtered) > 0 {
				if _, wErr := out.Write(filtered); wErr != nil {
					return &stdoutWriteError{err: wErr}
				}
			}
		}
		if rErr != nil {
			if errors.Is(rErr, unix.EINTR) {
				continue
			}
			if errors.Is(rErr, unix.EAGAIN) || errors.Is(rErr, unix.EWOULDBLOCK) {
				if revents&unix.POLLHUP != 0 {
					if tail := filter.Flush(); len(tail) > 0 {
						if _, wErr := out.Write(tail); wErr != nil {
							return &stdoutWriteError{err: wErr}
						}
					}
					return nil
				}
				continue
			}
			if errors.Is(rErr, unix.EIO) {
				if tail := filter.Flush(); len(tail) > 0 {
					if _, wErr := out.Write(tail); wErr != nil {
						return &stdoutWriteError{err: wErr}
					}
				}
				return nil
			}
			return fmt.Errorf("PTY 읽기 오류: %w", rErr)
		}
		if n == 0 {
			if tail := filter.Flush(); len(tail) > 0 {
				if _, wErr := out.Write(tail); wErr != nil {
					return &stdoutWriteError{err: wErr}
				}
			}
			return nil
		}
	}
}

type stdinResult struct {
	eof bool
	err error
}

func copyStdinLoop(stdinFd int, ptmxFd int, wake *wakePipe) stdinResult {
	inBuf := make([]byte, 16384)
	wakeFd := int32(wake.r.Fd())
	readPoll := []unix.PollFd{
		{Fd: int32(stdinFd), Events: unix.POLLIN},
		{Fd: wakeFd, Events: unix.POLLIN},
	}
	writePoll := []unix.PollFd{
		{Fd: int32(ptmxFd), Events: unix.POLLOUT},
		{Fd: wakeFd, Events: unix.POLLIN},
	}

	for {
		select {
		case <-wake.ch:
			return stdinResult{}
		default:
		}

		readPoll[0].Revents = 0
		readPoll[1].Revents = 0
		_, err := unix.Poll(readPoll, -1)
		if err != nil {
			if errors.Is(err, unix.EINTR) {
				continue
			}
			return stdinResult{err: err}
		}

		if readPoll[1].Revents&(unix.POLLIN|unix.POLLHUP|unix.POLLERR|unix.POLLNVAL) != 0 {
			return stdinResult{}
		}

		revents := readPoll[0].Revents
		if revents&(unix.POLLIN|unix.POLLHUP|unix.POLLERR|unix.POLLNVAL) == 0 {
			continue
		}
		if revents&unix.POLLNVAL != 0 {
			return stdinResult{eof: true}
		}

		n, rErr := unix.Read(stdinFd, inBuf)
		if n > 0 {
			pending := inBuf[:n]
			for len(pending) > 0 {
				select {
				case <-wake.ch:
					return stdinResult{}
				default:
				}

				written, wErr := unix.Write(ptmxFd, pending)
				if written > 0 {
					pending = pending[written:]
					if len(pending) == 0 {
						break
					}
				}
				if wErr != nil {
					if errors.Is(wErr, unix.EINTR) {
						continue
					}
					if errors.Is(wErr, unix.EAGAIN) || errors.Is(wErr, unix.EWOULDBLOCK) {
						writePoll[0].Revents = 0
						writePoll[1].Revents = 0
						_, pErr := unix.Poll(writePoll, -1)
						if pErr != nil {
							if errors.Is(pErr, unix.EINTR) {
								continue
							}
							return stdinResult{err: pErr}
						}
						if writePoll[1].Revents&(unix.POLLIN|unix.POLLHUP|unix.POLLERR|unix.POLLNVAL) != 0 {
							return stdinResult{}
						}
						if writePoll[0].Revents&(unix.POLLHUP|unix.POLLERR|unix.POLLNVAL) != 0 && writePoll[0].Revents&unix.POLLOUT == 0 {
							return stdinResult{err: unix.EIO}
						}
						continue
					}
					return stdinResult{err: wErr}
				}
			}
		}
		if rErr != nil {
			if errors.Is(rErr, unix.EINTR) || errors.Is(rErr, unix.EAGAIN) || errors.Is(rErr, unix.EWOULDBLOCK) {
				if revents&unix.POLLHUP != 0 {
					return stdinResult{eof: true}
				}
				continue
			}
			if errors.Is(rErr, unix.EIO) {
				return stdinResult{eof: true}
			}
			return stdinResult{err: rErr}
		}
		if n == 0 {
			return stdinResult{eof: true}
		}
	}
}

func signalChildGroup(pid int, sig syscall.Signal) {
	if pid <= 0 {
		return
	}
	// pty.Start는 Setsid: true로 새 세션을 열므로 자식 PID가 곧 프로세스 그룹 ID임
	_ = unix.Kill(-pid, sig)
}

func computeExitCode(waitErr error, readErr error, receivedSig syscall.Signal) int {
	if readErr != nil {
		return 1
	}
	if waitErr != nil {
		var exitErr *exec.ExitError
		if errors.As(waitErr, &exitErr) {
			if status, ok := exitErr.Sys().(syscall.WaitStatus); ok && status.Signaled() {
				return 128 + int(status.Signal())
			}
			if code := exitErr.ExitCode(); code >= 0 {
				return code
			}
		}
		return 1
	}
	if receivedSig != 0 {
		return 128 + int(receivedSig)
	}
	return 0
}

func parseArgs(argv []string) ([]string, string) {
	debugLog := os.Getenv("HDR_DEBUG")
	if debugLog == "" {
		debugLog = os.Getenv("RODEO_MAC_DEBUG")
	}
	args := argv

	if len(args) >= 2 && args[0] == "--debug" {
		debugLog = args[1]
		args = args[2:]
	}

	if len(args) > 0 && args[0] == "--" {
		return args[1:], debugLog
	}
	return append([]string{"rodeo"}, args...), debugLog
}

func run() int {
	cmdArgs, debugLog := parseArgs(os.Args[1:])
	if len(cmdArgs) == 0 {
		fmt.Fprintln(os.Stderr, "사용법: hdr [--debug 파일] [rodeo 인자...] 또는 hdr [--debug 파일] -- <명령어>")
		return 2
	}

	stdinFd := int(os.Stdin.Fd())
	if !term.IsTerminal(stdinFd) {
		fmt.Fprintln(os.Stderr, "hdr: 표준 입력이 대화형 터미널(TTY)이어야 합니다.")
		return 2
	}

	binPath, err := exec.LookPath(cmdArgs[0])
	if err != nil {
		fmt.Fprintf(os.Stderr, "hdr: PATH에서 '%s'를 찾을 수 없습니다.\n", cmdArgs[0])
		return 127
	}

	pbcopyBin := os.Getenv("HDR_PBCOPY")
	if pbcopyBin == "" {
		pbcopyBin = os.Getenv("RODEO_MAC_PBCOPY")
	}
	if pbcopyBin == "" {
		pbcopyBin = "/usr/bin/pbcopy"
	}

	ws, wsErr := pty.GetsizeFull(os.Stdin)

	wake, err := newWakePipe()
	if err != nil {
		fmt.Fprintf(os.Stderr, "hdr: 내부 파이프 생성 실패: %v\n", err)
		return 1
	}
	defer wake.CloseAll()

	worker := newClipboardWorker(pbcopyBin, debugLog)
	// defer는 LIFO이므로 restoreTerm보다 먼저 등록해 터미널 복원 완료 후 실행되게 함
	defer func() {
		failCount, lastErr := worker.Close()
		if failCount > 0 {
			fmt.Fprintf(os.Stderr, "hdr: 클립보드 복사 실패 %d회 (마지막 오류: %s)\n", failCount, lastErr)
		}
	}()

	oldState, err := term.MakeRaw(stdinFd)
	if err != nil {
		fmt.Fprintf(os.Stderr, "hdr: 터미널 raw 모드 전환 실패: %v\n", err)
		return 1
	}
	var restoreOnce sync.Once
	restoreTerm := func() {
		restoreOnce.Do(func() {
			if rErr := term.Restore(stdinFd, oldState); rErr != nil {
				fmt.Fprintf(os.Stderr, "\r\nhdr: 터미널 설정 복원 실패: %v\r\n", rErr)
			}
		})
	}
	defer restoreTerm()

	cmd := exec.Command(binPath, cmdArgs[1:]...)
	var ptmx *os.File
	if wsErr == nil {
		ptmx, err = pty.StartWithSize(cmd, ws)
	} else {
		ptmx, err = pty.Start(cmd)
	}
	if err != nil {
		restoreTerm()
		fmt.Fprintf(os.Stderr, "hdr: PTY 실행 실패: %v\n", err)
		return 1
	}

	ptmxClosed := false
	closePtmx := func() {
		if ptmxClosed {
			return
		}
		ptmxClosed = true
		runtime.KeepAlive(ptmx)
		_ = ptmx.Close()
	}
	defer closePtmx()

	ptmxFd := int(ptmx.Fd())
	if nbErr := setMasterNonblock(ptmxFd); nbErr != nil {
		closePtmx()
		signalChildGroup(cmd.Process.Pid, syscall.SIGKILL)
		_ = cmd.Wait()
		restoreTerm()
		fmt.Fprintf(os.Stderr, "hdr: PTY 비블로킹 설정 실패: %v\n", nbErr)
		return 1
	}

	winchCh := make(chan os.Signal, 1)
	signal.Notify(winchCh, syscall.SIGWINCH)
	defer signal.Stop(winchCh)
	_ = pty.InheritSize(os.Stdin, ptmx)

	termSigCh := make(chan os.Signal, 4)
	signal.Notify(termSigCh, syscall.SIGTERM, syscall.SIGHUP, syscall.SIGINT)
	defer signal.Stop(termSigCh)

	pid := cmd.Process.Pid
	filter := newOsc52Filter(worker.Enqueue)

	readDone := make(chan error, 1)
	go func() {
		readDone <- readPtyLoop(ptmxFd, wake, filter, os.Stdout)
	}()

	stdinDone := make(chan stdinResult, 1)
	go func() {
		stdinDone <- copyStdinLoop(stdinFd, ptmxFd, wake)
	}()

	waitCh := make(chan error, 1)
	go func() {
		waitCh <- cmd.Wait()
	}()

	var (
		readErr       error
		waitErr       error
		receivedSig   syscall.Signal
		readFinished  bool
		stdinFinished bool
		childExited   bool
		shuttingDown  bool

		termTimer  *time.Timer
		termCh     <-chan time.Time
		killTimer  *time.Timer
		killCh     <-chan time.Time
		drainTimer *time.Timer
		drainCh    <-chan time.Time
	)

	stopShutdownTimers := func() {
		if termTimer != nil {
			termTimer.Stop()
			termCh = nil
		}
		if killTimer != nil {
			killTimer.Stop()
			killCh = nil
		}
	}
	defer func() {
		stopShutdownTimers()
		if drainTimer != nil {
			drainTimer.Stop()
		}
	}()

	startShutdown := func(firstSig syscall.Signal, termAfter, killAfter time.Duration) {
		if shuttingDown || childExited {
			return
		}
		shuttingDown = true
		signalChildGroup(pid, firstSig)
		if firstSig != syscall.SIGTERM && termAfter > 0 {
			termTimer = time.NewTimer(termAfter)
			termCh = termTimer.C
		}
		if killAfter > 0 {
			killTimer = time.NewTimer(killAfter)
			killCh = killTimer.C
		}
	}

	for !readFinished || !childExited {
		select {
		case <-winchCh:
			if !ptmxClosed {
				_ = pty.InheritSize(os.Stdin, ptmx)
			}

		case err := <-readDone:
			readDone = nil
			readFinished = true
			readErr = err

			// 출력 루프가 끝났으므로 입력 루프도 깨워 종료한 뒤 즉시 PTY 마스터를 닫음
			wake.Trigger()
			if !stdinFinished {
				<-stdinDone
				stdinFinished = true
				stdinDone = nil
			}
			closePtmx()

			if !childExited {
				startShutdown(syscall.SIGHUP, 500*time.Millisecond, 1500*time.Millisecond)
			}

		case res := <-stdinDone:
			stdinDone = nil
			stdinFinished = true
			if (res.eof || res.err != nil) && !readFinished && !childExited {
				startShutdown(syscall.SIGHUP, 1*time.Second, 2*time.Second)
			}

		case err := <-waitCh:
			waitCh = nil
			childExited = true
			waitErr = err
			stopShutdownTimers()
			// 자식이 종료된 뒤 백그라운드 손자 프로세스가 슬레이브 FD를 쥐고 있는 경우 방어
			if !readFinished && drainTimer == nil {
				drainTimer = time.NewTimer(300 * time.Millisecond)
				drainCh = drainTimer.C
			}

		case sig := <-termSigCh:
			sysSig, ok := sig.(syscall.Signal)
			if !ok {
				sysSig = syscall.SIGTERM
			}
			if !shuttingDown {
				receivedSig = sysSig
				if sysSig == syscall.SIGTERM {
					startShutdown(syscall.SIGTERM, 0, 1500*time.Millisecond)
				} else {
					startShutdown(sysSig, 1*time.Second, 2*time.Second)
				}
			} else {
				if !childExited {
					signalChildGroup(pid, syscall.SIGKILL)
				}
				wake.Trigger()
			}

		case <-termCh:
			termCh = nil
			if !childExited {
				signalChildGroup(pid, syscall.SIGTERM)
			}

		case <-killCh:
			killCh = nil
			if !childExited {
				signalChildGroup(pid, syscall.SIGKILL)
			}
			wake.Trigger()

		case <-drainCh:
			drainCh = nil
			wake.Trigger()
		}
	}

	wake.CloseAll()
	// 클립보드 워커 대기보다 먼저 터미널 모드를 즉시 복원
	restoreTerm()

	if readErr != nil {
		fmt.Fprintf(os.Stderr, "hdr: %v\n", readErr)
	}

	return computeExitCode(waitErr, readErr, receivedSig)
}

func main() {
	os.Exit(run())
}

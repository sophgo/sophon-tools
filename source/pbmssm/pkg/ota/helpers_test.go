package ota

import (
	"path/filepath"
	"sync"
	"testing"
	"time"

	"bmssm/database"
)

// ---------------------------------------------------------------
// 测试夹具：可注入 runner / flags / 临时 DB
// ---------------------------------------------------------------

// recordingRunner 记录所有调用，可按需返回错误。
type recordingRunner struct {
	mu    sync.Mutex
	calls []runnerCall
	fail  bool // true 则返回错误
}

type runnerCall struct {
	Name string
	Args []string
}

func (r *recordingRunner) run(name string, args ...string) (string, string, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.calls = append(r.calls, runnerCall{Name: name, Args: append([]string(nil), args...)})
	if r.fail {
		return "", "simulated failure", errNotImplemented
	}
	return "ok", "", nil
}

func (r *recordingRunner) calls_() []runnerCall {
	r.mu.Lock()
	defer r.mu.Unlock()
	out := make([]runnerCall, len(r.calls))
	copy(out, r.calls)
	return out
}

// newTestEngine 构造带临时 DB 与可注入依赖的引擎。
// flag 标志路径重定向到临时目录，避免触碰真实 /dev/shm。
// 返回 flags 指针便于用例在运行中翻转 success/error 标志。
func newTestEngine(t *testing.T, dryRun bool) (*Engine, *recordingRunner, PathConfig) {
	t.Helper()
	dbPath := filepath.Join(t.TempDir(), "test.db")
	db, err := database.InitDB(dbPath)
	if err != nil {
		t.Fatalf("init db: %v", err)
	}
	if err := database.Migrate(db); err != nil {
		t.Fatalf("migrate: %v", err)
	}
	t.Cleanup(func() { db.Close() })

	runner := &recordingRunner{}
	paths := DefaultPathConfig()
	paths.SOCExecDir = filepath.Join(t.TempDir(), "ota")
	e := NewEngine(db, runner.run, dryRun, paths)
	e.diskUsageFn = func(string) (float64, error) { return 0.25, nil }
	return e, runner, paths
}

// waitForStatus 轮询 workflow 状态直到匹配或超时。
func waitForStatus(t *testing.T, e *Engine, id string, want int, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		wf, err := e.Query(id)
		if err == nil && wf.Status == want {
			return
		}
		time.Sleep(5 * time.Millisecond)
	}
	wf, _ := e.Query(id)
	got := -1
	if wf != nil {
		got = wf.Status
	}
	t.Fatalf("waitForStatus: id=%s want=%d, got=%d (timeout)", id, want, got)
}

package ota

import (
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestUnconfirmedReplacementIsNotLaunched(t *testing.T) {
	e, runner, _ := newTestEngine(t, false)
	e.paths.SOCOTADir = t.TempDir()
	e.paths.SOCWorkRoot = t.TempDir()
	createOTAFixture(t, e.paths.SOCOTADir, "fw.tgz", map[string]string{"sdcard/local_update.sh": "#!/bin/sh\nexit 0", "sdcard/md5.txt": "other"})
	var flow Workflow
	if err := json.Unmarshal([]byte(`{"product":"SE7","fileName":"fw.tgz","sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","flashData":true}`), &flow); err != nil {
		t.Fatal(err)
	}
	err := e.runSOC(flow)
	if err == nil || !strings.Contains(err.Error(), "SHA-256") || len(runner.calls_()) != 0 {
		t.Fatalf("replacement: err=%v, calls=%v", err, runner.calls_())
	}
}
func TestPackageScriptFailureMarker(t *testing.T) {
	dir := t.TempDir()
	for name, content := range map[string]string{"local_update.sh": "#!/bin/sh\necho 'update failed'\n", "md5.txt": "x"} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(content), 0755); err != nil {
			t.Fatal(err)
		}
	}
	if err := runPackageScript(dir); err == nil || !strings.Contains(err.Error(), "update failed") {
		t.Fatalf("zero exit failure became %v", err)
	}
}

func testDigest(t *testing.T, path string) string {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return fmt.Sprintf("%x", sha256.Sum256(data))
}

func TestPackageWorkflow(t *testing.T) {
	for _, tc := range []struct {
		name, script, wantInfo string
		status                 int
	}{
		{"success", "exit 0", "completed", StatusSuccess},
		{"missing", "", "local_update.sh", StatusFail},
		{"nonzero", "exit 7", "exit status 7", StatusFail},
		{"reported failure", "echo 'update failed'", "update failed", StatusFail},
	} {
		t.Run(tc.name, func(t *testing.T) {
			e, _, _ := newTestEngine(t, false)
			e.paths.SOCOTADir = t.TempDir()
			e.paths.SOCWorkRoot = t.TempDir()
			files := map[string]string{"sdcard/md5.txt": "manifest"}
			if tc.script != "" {
				files["sdcard/local_update.sh"] = "#!/bin/sh\n[ \"$#\" = 1 ] && [ \"$1\" = \"$PWD/md5.txt\" ] && [ \"$(cat md5.txt)\" = manifest ] || exit 91\n" + tc.script + "\n"
			}
			pkg := createOTAFixture(t, e.paths.SOCOTADir, "fw.tgz", files)
			digest := testDigest(t, pkg)
			e.Start()
			defer e.Stop()
			flow := Workflow{Product: "SE7", FileName: "fw.tgz", SHA256: digest}
			if err := e.EnqueueFlow(&flow); err != nil {
				t.Fatal(err)
			}
			waitForStatus(t, e, flow.WorkflowID, tc.status, 3*time.Second)
			wf, err := e.Query(flow.WorkflowID)
			if err != nil || !strings.Contains(wf.Info, tc.wantInfo) {
				t.Fatalf("workflow=%+v err=%v", wf, err)
			}
		})
	}
}

func TestLegacyDataOptionUsesPackageDefault(t *testing.T) {
	e, _, _ := newTestEngine(t, false)
	e.paths.SOCOTADir = t.TempDir()
	e.paths.SOCWorkRoot = t.TempDir()
	// A pre-migration caller still sending flashData and cmdFlag must
	// invoke the same one-argument SDK contract as a new client.
	script := `#!/bin/sh
test "$#" = 1 && test "$1" = "$PWD/md5.txt"
`
	pkg := createOTAFixture(t, e.paths.SOCOTADir, "fw.tgz", map[string]string{"md5.txt": "x", "local_update.sh": script})
	var flow Workflow
	if err := json.Unmarshal([]byte(`{"fileName":"fw.tgz","product":"SE7","flashData":true,"cmdFlag":"LAST_PART_NOT_FLASH=0"}`), &flow); err != nil {
		t.Fatal(err)
	}
	flow.SHA256 = testDigest(t, pkg)
	if err := e.runSOC(flow); err != nil {
		t.Fatal(err)
	}
}

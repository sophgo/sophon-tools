package ota

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"

	"golang.org/x/sys/unix"
)

func ValidDigest(digest string) bool {
	b, err := hex.DecodeString(digest)
	return err == nil && len(b) == sha256.Size && strings.ToLower(digest) == digest
}

// Extract and hash the same byte stream. Uploaders can replace the source at
// any time; no executable or recovery input is reopened from that directory.
func (e *Engine) runSOC(flow Workflow) error {
	if !isValidOTAPkg(flow.FileName) || !ValidDigest(flow.SHA256) {
		return errors.New("firmware filename and confirmed SHA-256 required")
	}
	if err := os.MkdirAll(e.paths.SOCWorkRoot, 0700); err != nil {
		return err
	}
	stage, err := os.MkdirTemp(e.paths.SOCWorkRoot, "stage-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(stage)
	src, err := os.Open(filepath.Join(e.paths.SOCOTADir, flow.FileName))
	if err != nil {
		return err
	}
	defer src.Close()
	digest := sha256.New()
	stream := io.TeeReader(src, digest)
	if err := extractArchive(stream, stage); err != nil {
		return fmt.Errorf("extract firmware: %w", err)
	}
	if _, err := io.Copy(io.Discard, stream); err != nil {
		return err
	}
	if hex.EncodeToString(digest.Sum(nil)) != flow.SHA256 {
		return errors.New("firmware SHA-256 changed after confirmation")
	}
	payload := filepath.Join(stage, "sdcard")
	if _, err := os.Stat(payload); os.IsNotExist(err) {
		payload = stage
	}
	for _, name := range []string{"local_update.sh", "md5.txt"} {
		fi, err := os.Lstat(filepath.Join(payload, name))
		if err != nil || !fi.Mode().IsRegular() {
			return fmt.Errorf("firmware requires regular %s", name)
		}
	}
	if err := os.Chmod(filepath.Join(payload, "local_update.sh"), 0700); err != nil {
		return err
	}
	if err := e.publishPayload(payload); err != nil {
		return fmt.Errorf("stage recovery files: %w", err)
	}
	e.updateStatus(flow.ID, StatusRunning, "local_update.sh running")
	return e.runPackage(e.paths.SOCExecDir)
}

// Recovery reads the physical DATA partition on the next boot. Publish all files
// together there. Keep the pre-migration directory (including older uploads).
func (e *Engine) publishPayload(payload string) error {
	dest := e.paths.SOCExecDir
	legacy := filepath.Join(e.paths.SOCWorkRoot, "before-package-ota")
	if _, err := os.Lstat(legacy); os.IsNotExist(err) {
		if err := os.Rename(dest, legacy); os.IsNotExist(err) {
			if err := os.Mkdir(legacy, 0700); err != nil {
				return err
			}
		} else if err != nil {
			return err
		}
	}
	if err := unix.Renameat2(unix.AT_FDCWD, payload, unix.AT_FDCWD, dest, unix.RENAME_EXCHANGE); errors.Is(err, unix.ENOENT) {
		return os.Rename(payload, dest)
	} else {
		return err
	}
}

func runPackageScript(dir string) error {
	cmd := exec.Command(filepath.Join(dir, "local_update.sh"), filepath.Join(dir, "md5.txt"))
	cmd.Dir = dir
	out, err := cmd.CombinedOutput()
	for _, line := range strings.Split(string(out), "\n") {
		if strings.EqualFold(strings.TrimSpace(line), "update failed") {
			return errors.New("local_update.sh: update failed")
		}
	}
	if err != nil {
		return fmt.Errorf("local_update.sh: %w: %.512s", err, strings.TrimSpace(string(out)))
	}
	return nil
}

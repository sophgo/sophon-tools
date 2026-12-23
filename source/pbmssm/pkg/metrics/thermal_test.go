package metrics

import (
	"os"
	"testing"
)

// gatedNpuReader 模拟 CV84X6 门控：enable 文件未写 1 前 npu_usage 输出提示句，
// 写入后返回真实数字内容。
type gatedNpuReader struct {
	usagePath  string
	enablePath string
	gated      string
	after      string
	enabled    bool
}

func (g *gatedNpuReader) ReadFile(path string) ([]byte, error) {
	switch path {
	case g.usagePath:
		if g.enabled {
			return []byte(g.after), nil
		}
		return []byte(g.gated), nil
	case g.enablePath:
		if g.enabled {
			return []byte(`"enable": 1`), nil
		}
		return []byte(`"enable": 0`), nil
	}
	return nil, os.ErrNotExist
}

// ---------------------------------------------------------------
// ChipTemp — /sys/class/thermal/thermal_zone0/temp (milli-celsius → ℃)
// ---------------------------------------------------------------

func TestChipTemp(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/class/thermal/thermal_zone0/temp": "39000\n",
	}}
	c := NewCollector(fr, nil)
	got := c.ChipTemp()
	want := 39
	if got != want {
		t.Errorf("ChipTemp() = %d, want %d", got, want)
	}
}

func TestChipTempMissing(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{}}
	c := NewCollector(fr, nil)
	if got := c.ChipTemp(); got != 0 {
		t.Errorf("ChipTemp() = %d, want 0 when missing", got)
	}
}

// ---------------------------------------------------------------
// BoardTemp — /sys/class/thermal/thermal_zone1/temp (milli-celsius → ℃)
// ---------------------------------------------------------------

func TestBoardTemp(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/class/thermal/thermal_zone1/temp": "42000\n",
	}}
	c := NewCollector(fr, nil)
	got := c.BoardTemp()
	want := 42
	if got != want {
		t.Errorf("BoardTemp() = %d, want %d", got, want)
	}
}

func TestBoardTempMissing(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{}}
	c := NewCollector(fr, nil)
	if got := c.BoardTemp(); got != 0 {
		t.Errorf("BoardTemp() = %d, want 0 when missing", got)
	}
}

// ---------------------------------------------------------------
// TPUUsage — /sys/class/bm-sophon/bm-sophon0/device/npu_usage（新版统一驱动）
// 或 /sys/class/bm-tpu/bm-tpu0/device/npu_usage（旧版驱动），内容形如
// "usage:0 avusage:0"，取 usage: 后数字（%）
// ---------------------------------------------------------------

// 新版统一 bm-sophon 驱动：CV84X6 4 核 5 行输出（实测 5.10.4-5b54a0e23）。
const npuUsageBmSophon5Lines = "usage:12 avusage:2\n" +
	"core0 npu usage : 10        average: 2\n" +
	"core1 npu usage : 12        average: 2\n" +
	"core2 npu usage : 14        average: 2\n" +
	"core3 npu usage : 12        average: 2\n"

func TestTPUUsageBmSophonPath(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		npuUsagePathBmSophon: npuUsageBmSophon5Lines,
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUUsage(); got != 12 {
		t.Errorf("TPUUsage() = %d, want 12 (bm-sophon 新路径)", got)
	}
}

func TestTPUAverageUsageBmSophonPath(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		npuUsagePathBmSophon: npuUsageBmSophon5Lines,
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUAverageUsage(); got != 2 {
		t.Errorf("TPUAverageUsage() = %d, want 2 (bm-sophon 新路径 avusage)", got)
	}
}

// 两代路径同时存在（驱动过渡/测试夹具）时必须优先 bm-sophon。
func TestTPUUsagePrefersBmSophonOverBmTpu(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		npuUsagePathBmSophon: "usage:12 avusage:2\n",
		npuUsagePathBmTpu:    "usage:42 avusage:40\n",
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUUsage(); got != 12 {
		t.Errorf("TPUUsage() = %d, want 12（应优先 bm-sophon）", got)
	}
}

// 新版驱动下旧 /sys/class/bm-tpu 不存在时不得报错、不得误读。
func TestTPUUsageBmSophonOnly(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/proc/cpuinfo":      "model name\t: cv84x6\n",
		npuUsagePathBmSophon: npuUsageBmSophon5Lines,
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUUsage(); got != 12 {
		t.Errorf("TPUUsage() = %d, want 12（仅 bm-sophon 存在）", got)
	}
	if got := c.TPUAverageUsage(); got != 2 {
		t.Errorf("TPUAverageUsage() = %d, want 2（仅 bm-sophon 存在）", got)
	}
}

// 门控未开（驱动输出提示句）时自动写同目录 npu_usage_enable=1 并重读。
func TestTPUUsageEnableGateWrittenAndRetried(t *testing.T) {
	dir := t.TempDir()
	usageDir := dir + "/device"
	if err := os.MkdirAll(usageDir, 0755); err != nil {
		t.Fatal(err)
	}
	usagePath := usageDir + "/npu_usage"
	enablePath := usageDir + "/npu_usage_enable"
	if err := os.WriteFile(enablePath, []byte(`"enable": 0`), 0644); err != nil {
		t.Fatal(err)
	}
	// 首次读到门控提示，写入 enable 后返回数字：用自定义 reader 模拟。
	seq := &gatedNpuReader{
		usagePath:  usagePath,
		enablePath: enablePath,
		gated:      "Please, set [Usage enable] to 1\n",
		after:      npuUsageBmSophon5Lines,
	}
	oldCandidates := npuUsageCandidates
	npuUsageCandidates = []string{usagePath}
	oldWriter := npuUsageEnableWriter
	var wrotePath string
	npuUsageEnableWriter = func(p string, b []byte, perm os.FileMode) error {
		wrotePath = p
		if p == enablePath {
			seq.enabled = true
		}
		return nil
	}
	defer func() {
		npuUsageCandidates = oldCandidates
		npuUsageEnableWriter = oldWriter
	}()

	c := NewCollector(seq, nil)
	if got := c.TPUUsage(); got != 12 {
		t.Errorf("TPUUsage() = %d, want 12（使能后重读）", got)
	}
	if wrotePath != enablePath {
		t.Errorf("wrote %q, want %q", wrotePath, enablePath)
	}
}

// 已使能（直接输出数字）时不得再写 npu_usage_enable（避免每次采集多余写操作）。
func TestTPUUsageEnableGateNotRewrittenWhenEnabled(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		npuUsagePathBmSophon: npuUsageBmSophon5Lines,
	}}
	oldWriter := npuUsageEnableWriter
	wrote := false
	npuUsageEnableWriter = func(string, []byte, os.FileMode) error {
		wrote = true
		return nil
	}
	defer func() { npuUsageEnableWriter = oldWriter }()
	c := NewCollector(fr, nil)
	if got := c.TPUUsage(); got != 12 {
		t.Errorf("TPUUsage() = %d, want 12", got)
	}
	if wrote {
		t.Error("npu_usage_enable 被重复写入（已使能时不应写）")
	}
}

func TestTPUUsage(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/class/bm-tpu/bm-tpu0/device/npu_usage": "usage:0 avusage:0\n",
	}}
	c := NewCollector(fr, nil)
	got := c.TPUUsage()
	want := 0
	if got != want {
		t.Errorf("TPUUsage() = %d, want %d", got, want)
	}
}

func TestTPUUsageNonZero(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/class/bm-tpu/bm-tpu0/device/npu_usage": "usage:42 avusage:40\n",
	}}
	c := NewCollector(fr, nil)
	got := c.TPUUsage()
	want := 42
	if got != want {
		t.Errorf("TPUUsage() = %d, want %d (avusage discarded)", got, want)
	}
}

func TestTPUUsageMissing(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{}}
	c := NewCollector(fr, nil)
	if got := c.TPUUsage(); got != 0 {
		t.Errorf("TPUUsage() = %d, want 0 when missing", got)
	}
}

// ---------------------------------------------------------------
// TPUMem — /sys/kernel/debug/ion/bm_npu_heap_dump/total_mem (bytes → MB)
// 真值 4141875200 B = 3950 MiB
// ---------------------------------------------------------------

func TestTPUMem(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/kernel/debug/ion/bm_npu_heap_dump/total_mem": "4141875200\n",
	}}
	c := NewCollector(fr, nil)
	got := c.TPUMem()
	want := 3950.0
	if got != want {
		t.Errorf("TPUMem() = %v, want %v", got, want)
	}
}

func TestTPUMemMissing(t *testing.T) {
	// 非 root 读不到 debugfs，应降级返 0
	fr := &fakeFileReader{files: map[string]string{}}
	c := NewCollector(fr, nil)
	if got := c.TPUMem(); got != 0 {
		t.Errorf("TPUMem() = %v, want 0 when missing (non-root 降级)", got)
	}
}

// TestTPUMemCv84x6 CV84X2 的 ion heap 前缀为 cvi_（cvi_npu_heap_dump/total_mem），
// 而非 bm_ 前缀。值 4141875200 B = 3950 MiB。
func TestTPUMemCv84x6(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/proc/cpuinfo": "model name	: cv84x6\n",
		"/sys/kernel/debug/ion/cvi_npu_heap_dump/total_mem": "4141875200\n",
	}}
	c := NewCollector(fr, nil)
	got := c.TPUMem()
	want := 3950.0
	if got != want {
		t.Errorf("TPUMem() = %v, want %v", got, want)
	}
}

// TestTPUMemCv84x6BmPathAbsent CV84X2 上 bm_ 前缀路径不存在时仍应正确降级返 0，
// 而非因误读 bm_ 路径得到异常值。
func TestTPUMemCv84x6BmPathAbsent(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/proc/cpuinfo": "model name	: cv84x6\n",
		// 仅提供 cvi_ 路径，bm_ 路径缺失
		"/sys/kernel/debug/ion/cvi_npu_heap_dump/total_mem": "0\n",
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUMem(); got != 0 {
		t.Errorf("TPUMem() = %v, want 0 when cvi total_mem is 0", got)
	}
}

// ---------------------------------------------------------------
// TPUAverageUsage — avusage: 字段
// ---------------------------------------------------------------

func TestTPUAverageUsage(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/class/bm-tpu/bm-tpu0/device/npu_usage": "usage:0 avusage:0\n",
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUAverageUsage(); got != 0 {
		t.Errorf("TPUAverageUsage() = %d, want 0", got)
	}
}

func TestTPUAverageUsageNonZero(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{
		"/sys/class/bm-tpu/bm-tpu0/device/npu_usage": "usage:42 avusage:40\n",
	}}
	c := NewCollector(fr, nil)
	if got := c.TPUAverageUsage(); got != 40 {
		t.Errorf("TPUAverageUsage() = %d, want 40", got)
	}
}

func TestTPUAverageUsageMissing(t *testing.T) {
	fr := &fakeFileReader{files: map[string]string{}}
	c := NewCollector(fr, nil)
	if got := c.TPUAverageUsage(); got != 0 {
		t.Errorf("TPUAverageUsage() = %d, want 0 when missing", got)
	}
}

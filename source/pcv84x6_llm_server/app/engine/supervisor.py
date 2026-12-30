"""Unified GGUF runtime process supervisor and plugin registry.

Supervises unmodified upstream GGML binaries (``llama-server``, ``whisper-server``,
and reserved plugin slots for ``audio.cpp`` TTS and ``stable-diffusion.cpp`` image
generation) paired with ``libggml-cv84x6.so`` (``cv84x6-gguf-jit``).

Key invariants:
* Child processes run in their own process group (``start_new_session=True``).
* Stopping sends ``SIGTERM`` to the full process group and waits for exit so
  CV84X6 ION heaps return cleanly to ``0 B``.
* Runtime binaries are resolved from the bundled install tree first
  (``<install_dir>/runtime``), then ``CV84X6_RUNTIME_DIR``, then system
  ``/opt/sophon/cv84x6-gguf-jit``, then ``PATH``.
"""

from __future__ import annotations

import abc
import asyncio
import logging
import os
import shutil
import signal
import socket
import subprocess
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import httpx

from .cores import CoreList, MultiDevices, build_cv84x6_env
from .gguf_meta import GgufBundle

logger = logging.getLogger("supervisor")

BASE = Path(__file__).resolve().parent.parent.parent
DEFAULT_BUNDLED_RUNTIME = BASE / "runtime"
DEFAULT_SYSTEM_RUNTIME = Path("/opt/sophon/cv84x6-gguf-jit")
LIBSOPHON_LIB = "/opt/sophon/libsophon-current/lib"

# Conservative default context when neither operator nor GGUF specifies one, or
# when a model declares a 128k/256k context that would otherwise over-allocate KV
# on a 64GB EVB before continuous batching.
DEFAULT_CHAT_CTX = 8192
MAX_AUTO_CHAT_CTX = 16384
DEFAULT_EMBED_CTX = 2048
DEFAULT_RERANK_CTX = 2048
DEFAULT_ASR_CTX = 4096
DEFAULT_OCR_CTX = 8192


class ReservedPluginError(RuntimeError):
    """Raised when a caller invokes a reserved plugin slot not yet active."""

    def __init__(self, plugin_name: str, endpoint: str, message: str) -> None:
        super().__init__(message)
        self.plugin_name = plugin_name
        self.endpoint = endpoint


@dataclass(frozen=True)
class RuntimeLaunchSpec:
    """Everything needed to launch and health-check a supervised child server."""

    plugin: str
    argv: list[str]
    env: dict[str, str]
    port: int
    health_url: str
    base_url: str
    context_length: int
    supports_vision: bool = False
    supports_audio: bool = False
    startup_timeout_s: float = 300.0


@dataclass(frozen=True)
class PluginDescriptor:
    """Public metadata for a registered or reserved runtime plugin slot."""

    name: str
    binary: str
    modalities: tuple[str, ...]
    endpoints: tuple[str, ...]
    status: str  # "active" | "reserved"
    abi: str
    description: str

    def public(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "binary": self.binary,
            "kind": self.modalities[0] if self.modalities else "",
            "endpoint": self.endpoints[0] if self.endpoints else "",
            "modalities": list(self.modalities),
            "endpoints": list(self.endpoints),
            "status": self.status,
            "abi": self.abi,
            "description": self.description,
        }


def find_runtime_roots() -> list[Path]:
    """Candidate directories holding ``bin/`` and ``libexec/{llama,whisper,sd}/``."""
    roots: list[Path] = []
    env_dir = os.environ.get("CV84X6_RUNTIME_DIR", "").strip()
    if env_dir:
        roots.append(Path(env_dir))
    roots.append(DEFAULT_BUNDLED_RUNTIME)
    roots.append(Path("/opt/sophgo/cv84x6_llm_server/runtime"))
    roots.append(DEFAULT_SYSTEM_RUNTIME)
    # Deduplicate preserving order.
    seen: set[str] = set()
    unique: list[Path] = []
    for r in roots:
        key = str(r)
        if key not in seen:
            seen.add(key)
            unique.append(r)
    return unique


def resolve_binary(name: str, suite: str, env_override: str | None = None) -> tuple[Path, Path | None]:
    """Locate an upstream binary and its matching ``libggml-cv84x6.so`` plugin.

    Prefers the direct binary under ``libexec/<suite>/bin/<name>`` paired with
    its ``libexec/<suite>/lib/libggml-cv84x6.so`` (so ``$ORIGIN/../lib`` RUNPATH
    resolves cleanly without wrapper assumptions), falling back to ``bin/<name>``
    and ``PATH``.
    """
    if env_override:
        override = os.environ.get(env_override, "").strip()
        if override:
            p = Path(override)
            if p.is_file():
                plugin = _find_plugin_near(p, suite)
                return p, plugin

    for root in find_runtime_roots():
        direct = root / "libexec" / suite / "bin" / name
        if direct.is_file():
            plugin = _find_plugin_under(root, suite)
            return direct, plugin
        wrapper = root / "bin" / name
        if wrapper.is_file():
            plugin = _find_plugin_under(root, suite)
            return wrapper, plugin

    found = shutil.which(name)
    if found:
        p = Path(found)
        return p, _find_plugin_near(p, suite)

    searched = ", ".join(str(r) for r in find_runtime_roots())
    raise FileNotFoundError(
        f"未找到 {name} 可执行文件（已搜索 {searched} 与 PATH）；"
        "请确认已安装 cv84x6-llm-server v1.0.0 离线包或设置 CV84X6_RUNTIME_DIR"
    )


def _find_plugin_under(root: Path, suite: str) -> Path | None:
    for candidate in (
        root / "libexec" / suite / "lib" / "libggml-cv84x6.so",
        root / "libexec" / "llama" / "lib" / "libggml-cv84x6.so",
        root / "lib" / "libggml-cv84x6.so",
    ):
        if candidate.exists():
            return candidate.resolve()
    return None


def _find_plugin_near(binary: Path, suite: str) -> Path | None:
    env_p = os.environ.get("GGML_BACKEND_PATH", "").strip()
    if env_p and Path(env_p).exists():
        return Path(env_p)
    for parent in (binary.parent.parent, binary.parent.parent.parent):
        found = _find_plugin_under(parent, suite)
        if found is not None:
            return found
    for root in find_runtime_roots():
        found = _find_plugin_under(root, suite)
        if found is not None:
            return found
    return None


def alloc_local_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


class RuntimePlugin(abc.ABC):
    """Abstract runtime plugin supervised by :class:`ProcessSupervisor`."""

    descriptor: PluginDescriptor

    @abc.abstractmethod
    def build_launch_spec(
        self,
        bundle: GgufBundle,
        *,
        port: int,
        max_concurrent: int = 2,
        context_length: int | None = None,
        dev_id: int = 0,
        core_list: CoreList = None,
        multi_mode: str = "none",
        multi_devices: MultiDevices = None,
        pp_split: str | None = None,
    ) -> RuntimeLaunchSpec:
        ...


class LlamaServerPlugin(RuntimePlugin):
    """Unmodified upstream ``llama-server`` + ``libggml-cv84x6.so`` (ABI v3)."""

    descriptor = PluginDescriptor(
        name="llama_server",
        binary="llama-server",
        modalities=("chat", "embedding", "rerank", "asr", "ocr"),
        endpoints=(
            "/v1/chat/completions",
            "/v1/embeddings",
            "/v1/rerank",
            "/v1/audio/transcriptions",
            "/v1/ocr",
        ),
        status="active",
        abi="ggml-backend-v3",
        description="上游 llama.cpp llama-server + libggml-cv84x6.so（LLM/VLM/Embedding/Rerank/Qwen3-ASR/VLM-OCR）",
    )

    def build_launch_spec(
        self,
        bundle: GgufBundle,
        *,
        port: int,
        max_concurrent: int = 2,
        context_length: int | None = None,
        dev_id: int = 0,
        core_list: CoreList = None,
        multi_mode: str = "none",
        multi_devices: MultiDevices = None,
        pp_split: str | None = None,
    ) -> RuntimeLaunchSpec:
        binary, plugin_so = resolve_binary("llama-server", "llama", "CV84X6_LLAMA_SERVER_BIN")

        kind = bundle.kind
        slots = max(1, min(8, int(max_concurrent or 1)))
        model_ctx = bundle.context_length

        if context_length and context_length > 0:
            eff_ctx = int(context_length)
        elif kind == "embedding":
            eff_ctx = min(model_ctx or DEFAULT_EMBED_CTX, DEFAULT_EMBED_CTX)
        elif kind == "rerank":
            eff_ctx = min(model_ctx or DEFAULT_RERANK_CTX, DEFAULT_RERANK_CTX)
        elif kind == "asr":
            eff_ctx = min(model_ctx or DEFAULT_ASR_CTX, DEFAULT_ASR_CTX)
        elif kind == "ocr":
            eff_ctx = min(model_ctx or DEFAULT_OCR_CTX, DEFAULT_OCR_CTX)
        else:
            eff_ctx = min(model_ctx or DEFAULT_CHAT_CTX, MAX_AUTO_CHAT_CTX)
            if eff_ctx < 2048:
                eff_ctx = model_ctx or DEFAULT_CHAT_CTX

        argv = [
            str(binary),
            "-m", str(bundle.primary),
            "-ngl", "99",
            "--host", "127.0.0.1",
            "--port", str(port),
            "--no-webui",
        ]

        if bundle.mmproj is not None:
            argv.extend(["--mmproj", str(bundle.mmproj)])

        if kind == "embedding":
            argv.extend(["--embeddings", "-c", str(eff_ctx), "-b", str(eff_ctx), "-ub", str(eff_ctx)])
            if bundle.pooling:
                argv.extend(["--pooling", bundle.pooling])
            if bundle.mmproj is None:
                argv.append("-kvu")
        elif kind == "rerank":
            argv.extend([
                "--embeddings",
                "--pooling", "rank",
                "-c", str(eff_ctx),
                "-b", str(eff_ctx),
                "-ub", str(eff_ctx),
            ])
        elif kind == "asr":
            argv.extend(["-fa", "on", "-c", str(eff_ctx), "-np", "1"])
        else:
            # chat / ocr (VLM): continuous batching + flash attention + jinja + reasoning
            total_ctx = eff_ctx
            argv.extend([
                "-fa", "on",
                "-c", str(total_ctx),
                "-np", str(slots),
                "-cb",
                "--backend-sampling",
                "--jinja",
                "--reasoning-format", "deepseek",
            ])

        env = build_cv84x6_env(
            dict(os.environ),
            core_list=core_list,
            dev_id=dev_id,
            multi_mode=multi_mode,
            multi_devices=multi_devices,
            pp_split=pp_split,
        )
        if plugin_so is not None:
            env["GGML_BACKEND_PATH"] = str(plugin_so)
        ld_parts = [p for p in (env.get("LD_LIBRARY_PATH", ""), LIBSOPHON_LIB) if p]
        if LIBSOPHON_LIB not in env.get("LD_LIBRARY_PATH", "").split(":"):
            env["LD_LIBRARY_PATH"] = ":".join(ld_parts)

        base_url = f"http://127.0.0.1:{port}"
        return RuntimeLaunchSpec(
            plugin=self.descriptor.name,
            argv=argv,
            env=env,
            port=port,
            health_url=f"{base_url}/health",
            base_url=base_url,
            context_length=eff_ctx,
            supports_vision=bundle.supports_vision,
            supports_audio=bundle.supports_audio,
        )


class WhisperServerPlugin(RuntimePlugin):
    """Unmodified upstream ``whisper-server`` + ``libggml-cv84x6.so`` (ABI v3)."""

    descriptor = PluginDescriptor(
        name="whisper",
        binary="whisper-server",
        modalities=("asr",),
        endpoints=("/v1/audio/transcriptions",),
        status="active",
        abi="ggml-backend-v3",
        description="上游 whisper.cpp whisper-server + libggml-cv84x6.so（多语种语音转写）",
    )

    def build_launch_spec(
        self,
        bundle: GgufBundle,
        *,
        port: int,
        max_concurrent: int = 1,
        context_length: int | None = None,
        dev_id: int = 0,
        core_list: CoreList = None,
        multi_mode: str = "none",
        multi_devices: MultiDevices = None,
        pp_split: str | None = None,
    ) -> RuntimeLaunchSpec:
        binary, plugin_so = resolve_binary("whisper-server", "whisper", "CV84X6_WHISPER_SERVER_BIN")
        argv = [
            str(binary),
            "-m", str(bundle.primary),
            "--host", "127.0.0.1",
            "--port", str(port),
        ]
        env = build_cv84x6_env(
            dict(os.environ),
            core_list=core_list,
            dev_id=dev_id,
            multi_mode="none",
        )
        if plugin_so is not None:
            env["GGML_BACKEND_PATH"] = str(plugin_so)
        if LIBSOPHON_LIB not in env.get("LD_LIBRARY_PATH", "").split(":"):
            existing = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = f"{existing}:{LIBSOPHON_LIB}" if existing else LIBSOPHON_LIB

        base_url = f"http://127.0.0.1:{port}"
        return RuntimeLaunchSpec(
            plugin=self.descriptor.name,
            argv=argv,
            env=env,
            port=port,
            health_url=f"{base_url}/health",
            base_url=base_url,
            context_length=448,
            supports_vision=False,
            supports_audio=True,
            startup_timeout_s=120.0,
        )


class AudioCppTtsPlugin(RuntimePlugin):
    """Reserved plugin slot for ``audio.cpp`` (``/v1/audio/speech`` TTS)."""

    descriptor = PluginDescriptor(
        name="audio_cpp",
        binary="audiocpp_server",
        modalities=("tts",),
        endpoints=("/v1/audio/speech",),
        status="reserved",
        abi="ggml-backend-v2",
        description="预留扩展位：audio.cpp 语音合成（Kokoro / Qwen3-TTS / IndexTTS2），计划二期接入 /v1/audio/speech",
    )

    def build_launch_spec(self, bundle: GgufBundle, **kwargs) -> RuntimeLaunchSpec:
        raise ReservedPluginError(
            self.descriptor.name,
            "/v1/audio/speech",
            "TTS（audio.cpp /v1/audio/speech）在 v1.0.0 中为预留插件位，将在后续版本开放",
        )


class StableDiffusionPlugin(RuntimePlugin):
    """Reserved plugin slot for ``stable-diffusion.cpp`` (``/v1/images/generations``)."""

    descriptor = PluginDescriptor(
        name="stable_diffusion_cpp",
        binary="sd-server",
        modalities=("image_gen",),
        endpoints=("/v1/images/generations",),
        status="reserved",
        abi="ggml-backend-v4",
        description="预留扩展位：stable-diffusion.cpp 文生图/图生图（SD1.5 / Z-Image / FLUX.3 / Qwen-Image），计划二期接入 /v1/images/generations",
    )

    def build_launch_spec(self, bundle: GgufBundle, **kwargs) -> RuntimeLaunchSpec:
        raise ReservedPluginError(
            self.descriptor.name,
            "/v1/images/generations",
            "文生图（stable-diffusion.cpp /v1/images/generations）在 v1.0.0 中为预留插件位，将在后续版本开放",
        )


PLUGIN_REGISTRY: dict[str, RuntimePlugin] = {
    LlamaServerPlugin.descriptor.name: LlamaServerPlugin(),
    WhisperServerPlugin.descriptor.name: WhisperServerPlugin(),
    AudioCppTtsPlugin.descriptor.name: AudioCppTtsPlugin(),
    StableDiffusionPlugin.descriptor.name: StableDiffusionPlugin(),
}


def get_plugin(name: str) -> RuntimePlugin:
    if name not in PLUGIN_REGISTRY:
        raise KeyError(f"unknown runtime plugin: {name!r}")
    return PLUGIN_REGISTRY[name]


def list_plugins() -> list[dict[str, Any]]:
    return [p.descriptor.public() for p in PLUGIN_REGISTRY.values()]


def list_reserved_plugins() -> list[dict[str, Any]]:
    return [p.descriptor.public() for p in PLUGIN_REGISTRY.values() if p.descriptor.status == "reserved"]


class ProcessSupervisor:
    """Supervises one child GGML server process inside a worker."""

    def __init__(self, spec: RuntimeLaunchSpec) -> None:
        self.spec = spec
        self.proc: subprocess.Popen | None = None
        self.started_at: float | None = None

    @property
    def pid(self) -> int | None:
        return self.proc.pid if self.proc is not None else None

    @property
    def alive(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    async def start(self) -> None:
        if self.alive:
            return
        logger.info(
            "launching %s on 127.0.0.1:%d: %s",
            self.spec.plugin,
            self.spec.port,
            " ".join(self.spec.argv),
        )
        self.started_at = time.monotonic()
        # Inherit the worker's stderr/stdout (which ModelManager redirected to
        # worker-<model_id>.log) so operators see llama-server / whisper logs
        # directly in the console's "查看日志" modal.
        # Ensure ggml_backend_load_all() always discovers libggml-cpu.so even
        # when the bundled runtime is relocated away from the build-time
        # GGML_BACKEND_DIR (/opt/sophon/cv84x6-gguf-jit/libexec/<sub >/lib).
        child_cwd: str | None = None
        if self.spec.argv:
            try:
                lib_dir = Path(self.spec.argv[0]).resolve().parent.parent / "lib"
                if (lib_dir / "libggml-cpu.so").is_file():
                    child_cwd = str(lib_dir)
            except OSError:
                child_cwd = None
        self.proc = subprocess.Popen(
            self.spec.argv,
            env=self.spec.env,
            cwd=child_cwd,
            stdin=subprocess.DEVNULL,
            stdout=None,
            stderr=None,
            start_new_session=True,
        )
        try:
            await self._wait_ready()
        except Exception:
            await self.stop()
            raise

    async def _wait_ready(self) -> None:
        deadline = time.monotonic() + self.spec.startup_timeout_s
        async with httpx.AsyncClient(timeout=2.0) as client:
            while time.monotonic() < deadline:
                if self.proc is None:
                    raise RuntimeError(f"{self.spec.plugin} process did not start")
                rc = self.proc.poll()
                if rc is not None:
                    raise RuntimeError(
                        f"{self.spec.plugin} 进程提前退出（exit code {rc}），请查看模型日志排查"
                    )
                try:
                    resp = await client.get(self.spec.health_url)
                    if resp.status_code == 200:
                        # llama-server returns {"status": "ok"} when loaded,
                        # 503 {"error": {"message": "Loading model"}} while loading.
                        try:
                            data = resp.json()
                            if isinstance(data, dict) and data.get("status") in ("loading model", "loading"):
                                await asyncio.sleep(0.4)
                                continue
                        except Exception:
                            pass
                        elapsed = time.monotonic() - (self.started_at or time.monotonic())
                        logger.info("%s ready on 127.0.0.1:%d in %.2fs",
                                    self.spec.plugin, self.spec.port, elapsed)
                        return
                except httpx.HTTPError:
                    pass
                await asyncio.sleep(0.35)
        raise TimeoutError(
            f"{self.spec.plugin} 在 {self.spec.startup_timeout_s:.0f}s 内未就绪"
        )

    async def stop(self, grace_s: float = 15.0) -> None:
        proc = self.proc
        if proc is None:
            return
        if proc.poll() is not None:
            self.proc = None
            return
        pid = proc.pid
        logger.info("stopping %s process group pid=%d (SIGTERM)", self.spec.plugin, pid)
        try:
            os.killpg(pid, signal.SIGTERM)
        except ProcessLookupError:
            self.proc = None
            return
        except OSError:
            try:
                proc.terminate()
            except OSError:
                pass

        deadline = time.monotonic() + grace_s
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                logger.info("%s pid=%d exited cleanly (rc=%d)", self.spec.plugin, pid, proc.returncode)
                self.proc = None
                return
            await asyncio.sleep(0.15)

        logger.warning("%s pid=%d did not exit within %.1fs; sending SIGKILL",
                       self.spec.plugin, pid, grace_s)
        try:
            os.killpg(pid, signal.SIGKILL)
        except OSError:
            try:
                proc.kill()
            except OSError:
                pass
        for _ in range(30):
            if proc.poll() is not None:
                break
            await asyncio.sleep(0.1)
        self.proc = None

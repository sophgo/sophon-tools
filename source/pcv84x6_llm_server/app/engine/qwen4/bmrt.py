"""One loaded device model, with host buffers sized from its actual network ports."""
import ctypes as C
from pathlib import Path
from types import SimpleNamespace

import numpy as np

from ..cores import open_aux


class DeviceModel:
    def __init__(self, path, library, dev_id, *, core_list=None):
        self.lib = C.CDLL(str(library))
        ptr, integer, name = C.c_void_p, C.c_int, C.c_char_p
        ints, pointers = C.POINTER(integer), C.POINTER(ptr)
        for symbol, result, args in (
            ("open", ptr, [name, integer]), ("close", None, [ptr]),
            ("net_count", integer, [ptr]), ("net_name", name, [ptr, integer]),
            ("net", ptr, [ptr, name]), ("port_count", integer, [ptr, C.c_bool]),
            ("port", name, [ptr, C.c_bool, integer, ints, ints, ints]),
            ("forward", C.c_bool, [ptr, ptr, pointers, pointers]),
        ):
            fn = getattr(self.lib, "cv_q4_" + symbol)
            fn.argtypes, fn.restype = args, result
        self.supports_expert_chain = hasattr(self.lib, "cv_q4_experts")
        if self.supports_expert_chain:
            self.lib.cv_q4_experts.argtypes = [ptr, ptr, ptr, ptr, pointers, ptr]
            self.lib.cv_q4_experts.restype = C.c_bool
        self.supports_recurrence = hasattr(self.lib, "cv_q4_recurrent_forward")
        if self.supports_recurrence:
            self.lib.cv_q4_recurrent_forward.argtypes = [ptr, ptr, integer, integer, integer,
                                                         C.c_bool, pointers, pointers]
            self.lib.cv_q4_recurrent_forward.restype = integer
            self.lib.cv_q4_recurrent_read.argtypes = [ptr, integer, ptr, C.c_size_t]
            self.lib.cv_q4_recurrent_read.restype = C.c_bool
            self.lib.cv_q4_recurrent_release.argtypes = [ptr]
            self.lib.cv_q4_recurrent_release.restype = None
        self.supports_prefix_kv = hasattr(self.lib, "cv_q4_prefix_attention")
        if self.supports_prefix_kv:
            self.lib.cv_q4_prefix_attention.argtypes = [ptr, ptr, integer, pointers, pointers]
            self.lib.cv_q4_prefix_attention.restype = integer
            self.lib.cv_q4_prefix_release.argtypes = [ptr]
            self.lib.cv_q4_prefix_release.restype = None
        self.handle = open_aux(self.lib, "cv_q4_open", core_list, bytes(Path(path)), dev_id)
        if not self.handle:
            raise RuntimeError(f"BMRuntime could not load {path} on device {dev_id}")
        try:
            self.networks = {self.lib.cv_q4_net_name(self.handle, i).decode()
                             for i in range(self.lib.cv_q4_net_count(self.handle))}
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.handle:
            self.lib.cv_q4_close(self.handle)
            self.handle = None

    def read_recurrent(self, layer, dest):
        if not self.handle or not self.lib.cv_q4_recurrent_read(
                self.handle, layer, dest.ctypes.data, dest.nbytes):
            raise RuntimeError(f"Could not read Qwen4 recurrent state at layer {layer}")

    def release_recurrent(self):
        if self.handle:
            self.lib.cv_q4_recurrent_release(self.handle)

    def release_prefix_kv(self):
        if self.handle:
            self.lib.cv_q4_prefix_release(self.handle)

    def experts(self, route, bank, merge, inputs):
        arrays = [np.ascontiguousarray(a) for a in inputs]
        if (tuple(a.size for a in arrays) != (2048, 8192, 4, 2048, 256)
                or any(a.dtype != np.float32 for a in arrays)):
            raise ValueError("Invalid Qwen4 expert chain inputs")
        output = merge.outputs[0].data
        if output.dtype != np.float32 or output.shape != (1, 8192):
            raise ValueError("Invalid Qwen4 expert merge output")
        ptrs = (C.c_void_p * len(arrays))(*(a.ctypes.data for a in arrays))
        if not self.lib.cv_q4_experts(self.handle, route.info, bank.info, merge.info,
                                      ptrs, output.ctypes.data):
            raise RuntimeError(f"BMRuntime expert chain failed in {bank.name}")
        return output

    def Net(self, name):
        if name not in self.networks:
            raise ValueError(f"missing Qwen4 network {name}")
        return Network(self, name)


class Network:
    def __init__(self, model, name):
        self.model, self.name = model, name
        self.info = model.lib.cv_q4_net(model.handle, name.encode())
        self.inputs = self._ports(False)
        self.outputs = self._ports(True)
        self.buffers = [(C.c_void_p * len(ports))(*(p.data.ctypes.data for p in ports))
                        for ports in (self.inputs, self.outputs)]

    def _ports(self, output):
        lib = self.model.lib
        count = lib.cv_q4_port_count(self.info, output)
        if count < 1:
            raise ValueError(f"{self.name} requires static single-stage ports")
        ports = []
        for i in range(count):
            dtype, rank, dims = C.c_int(), C.c_int(), (C.c_int * 8)()
            key = lib.cv_q4_port(self.info, output, i, C.byref(dtype), C.byref(rank), dims)
            shape = tuple(dims[:rank.value])
            if not key or dtype.value not in (0, 6) or not shape or min(shape) < 1:
                raise ValueError(f"unsupported port {self.name}[{i}]")
            array = np.empty(shape, dtype=np.float32 if dtype.value == 0 else np.int32)
            ports.append(SimpleNamespace(name=key.decode(), data=array))
        return ports

    def forward_prefix(self, rows, keys, values):
        inputs = type(self.buffers[0])(*self.buffers[0])
        for index, array in ((2, keys), (3, values)):
            if (len(self.inputs) <= index or self.inputs[index].data.shape != array.shape or
                    array.dtype != np.float32 or not array.flags.c_contiguous):
                return False
            inputs[index] = array.ctypes.data
        result = self.model.lib.cv_q4_prefix_attention(
            self.model.handle, self.info, rows, inputs, self.buffers[1])
        if result < 0:
            raise RuntimeError(f"BMRuntime prefix attention failed in {self.name}")
        return result == 1

    def forward_recurrent(self, layer, state_in, state_out, reuse):
        result = self.model.lib.cv_q4_recurrent_forward(
            self.model.handle, self.info, layer, state_in, state_out, reuse, *self.buffers)
        if result < 0:
            raise RuntimeError(f"BMRuntime recurrent forward failed in {self.name}")
        return result == 1

    def forward(self):
        if not self.model.handle or not self.model.lib.cv_q4_forward(
                self.model.handle, self.info, *self.buffers):
            raise RuntimeError(f"BMRuntime forward failed in {self.name}")

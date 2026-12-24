# VapourSynth-DeviceInfo

Query information about the CPU and the GPU selected as VapourSynth's Vulkan device.

<br />

## Installation

```sh
pip install -U vapoursynth-deviceinfo
```

<br />

## CPU Information

```python
cpu_info = core.deviceinfo.CPU()

# example usage
if cpu_info["architecture"] not in ("x86", "x86_64"):
    raise RuntimeError("This script only supports x86 processors.")
if cpu_info["optimization_level"] < 2:
    raise RuntimeError("This script requires a CPU with AVX2 support.")
```

Returns a python dictionary with the following information.

| Key | Description |
| --- | --- |
| `name` | CPU name, or `""` if unavailable. |
| `vendor` | CPU vendor [Full List](#cpu-vendors). |
| `cores_logical` | Logical CPU cores. |
| `cores_physical` | Physical CPU cores. |
| `architecture` | CPU architecture [Full List](#cpu-architectures). |
| `optimization_level` | Highest supported VapourSynth x86 plugin level as an integer [Full List](#cpu-optimization-levels). |
| `ram_total` | Total physical memory in bytes. |
| `ram_available` | Currently available memory in bytes, or `-1` if unavailable. |

<br />

## GPU Information

```python
gpu_info = core.deviceinfo.GPU()

# example usage
if not gpu_info["available"]:
    print("Using the CPU because no Vulkan GPU is available.", gpu_info["error"])
else:
    if gpu_info["vendor"] == "NVIDIA" and gpu_info["cuda_version"] >= [13, 0]:
        print("Using the Nvidia TensorRT backend.")
    if gpu_info["fp16_coopmatrix"]:
        print("Selecting fp16 model precision for faster inference.")
```

Returns a python dictionary with the following information.

| Key | Description |
| --- | --- |
| `available` | `1` if a GPU that works with VapourSynth is available, else `0`. |
| `error` | Vulkan error if no GPU is found, or `""` on success. |
| | |
| `name` | GPU name, or `""` if unavailable. |
| `vendor` | GPU vendor name [Full List](#gpu-vendors). |
| `type` | GPU type [Full List](#gpu-types). |
| `uuid` | Lowercase hexadecimal GPU UUID. |
| `driver_version` | GPU driver version. Some vendors might include some text here. |
| | |
| `vram_total` | Total GPU VRAM in bytes |
| `vram_available` | Currently available VRAM in bytes, or `-1` if unavailable. |
| `unified_memory` | `1` if VRAM is shared with system RAM, else `0`. |
| | |
| `fp16` | `1` if the GPU is capable of fp16 computation and storage, else `0`. |
| `fp16_coopmatrix` | `1` if fp16 is likely accelerated, else `0`. Some drivers may emulate this and it's not actually accelerated. |
| `bf16` | `1` if the GPU is capable of bf16 computation and storage, else `0`. |
| `bf16_coopmatrix` | `1` if bf16 is likely accelerated, else `0`. Some drivers may emulate this and it's not actually accelerated. |
| | |
| `cuda_index` | CUDA device index of the currently selected Vulkan GPU, or `-1` if not a CUDA device. |
| `cuda_version` | CUDA version supported by the driver as `[major, minor]`, or `[0, 0]` if not a CUDA device. |
| `cuda_compute_capability` | CUDA compute capability as `[major, minor]`, or `[0, 0]` if not a CUDA device. |
| | |
| `hip_index` | HIP device index of the currently selected Vulkan GPU, or `-1` if not a HIP device or not installed. |
| `hip_version` | HIP version currently installed `[major, minor, patch]`, or `[0, 0, 0]` if not a HIP device or not installed. |
| `hip_gfx_architecture` | AMD graphics architecture, for example `gfx1100`, or `""` if unavailable. |

<br />

## References

### CPU vendors

<table>
  <tr><td><code>AMD</code></td><td><code>Intel</code></td><td><code>unknown</code></td></tr>
  <tr><td><code>Apple</code></td><td><code>NVIDIA</code></td><td></td></tr>
  <tr><td><code>Arm</code></td><td><code>Qualcomm</code></td><td></td></tr>
</table>

### CPU architectures

| `architecture` | Meaning |
| --- | --- |
| `x86` | 32-bit x86 |
| `x86_64` | 64-bit x86 |
| `arm` | 32-bit ARM |
| `arm64` | 64-bit ARM |
| `unknown` | Unrecognized architecture |

### CPU optimization levels

| `optimization_level` | Architecture | Meaning |
| --- | --- | --- |
| `0` | arm, arm64, unknown | x86 levels do not apply |
| `1` | x86, x86_64 | Baseline x86 |
| `2` | x86, x86_64 | AVX2 (including F16C and FMA3) |
| `3` | x86, x86_64 | AVX-512 (adding AVX-512 F, CD, BW, DQ and VL) |
| `4` | x86, x86_64 | ZN4 (adding IFMA, VAES, VBMI, VBMI2, VNNI, BITALG, VPOPCNTDQ and GFNI) |

### GPU vendors

<table>
  <tr><td><code>AMD</code></td><td><code>Codeplay</code></td><td><code>Mesa</code></td><td><code>Samsung</code></td></tr>
  <tr><td><code>Ape</code></td><td><code>Google</code></td><td><code>Microsoft</code></td><td><code>VeriSilicon</code></td></tr>
  <tr><td><code>Apex Compute</code></td><td><code>Imagination Technologies</code></td><td><code>Mobileye</code></td><td><code>Vivante</code></td></tr>
  <tr><td><code>Apple</code></td><td><code>Intel</code></td><td><code>NVIDIA</code></td><td><code>VMware</code></td></tr>
  <tr><td><code>Arm</code></td><td><code>Kazan</code></td><td><code>PoCL</code></td><td><code>unknown</code></td></tr>
  <tr><td><code>Broadcom</code></td><td><code>Khronos</code></td><td><code>Qualcomm</code></td><td></td></tr>
</table>

### GPU types

| `type` | Meaning |
| --- | --- |
| `discrete` | Discrete GPU |
| `integrated` | Integrated GPU |
| `virtual` | Virtual GPU |
| `cpu` | Software Vulkan device running on the CPU |
| `other` | Other or unrecognized device type, or no available device |

<br />

## Build

Requires a C++17 compiler and Vulkan headers 1.4.311 or newer.

```sh
python -m pip install build
python -m build
```

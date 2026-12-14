# DXVK-Sarek with keyed mutex support

> Keyed mutex support for DXVK-Sarek on old Vulkan 1.2 GPUs, so video
> cutscenes that share decoded frames through `IDXGIKeyedMutex` stop
> rendering green.

Patched [DXVK-Sarek](https://github.com/pythonlover02/DXVK-Sarek) v1.15.0 for old
GPUs that are limited to Vulkan 1.1/1.2, with an implementation of
`IDXGIKeyedMutex` for shared textures.

## Why

DXVK 2.x and newer require Vulkan 1.3, so GPUs such as the Intel HD Graphics
4400 (Haswell) must use DXVK-Sarek. DXVK-Sarek does not implement
`IDXGIKeyedMutex`, which some games need to synchronize a video decoder MFT
writing into a shared texture with the renderer reading it. Without the
keyed mutex the video surface is never presented correctly and cutscenes show
up as a green screen.

Shared textures also require Wine's legacy `\\.\SharedGpuResource` device.
Wine 11 removed it, so this patch is meant to be used with
**Proton-CachyOS 10** (Wine 10) or another Wine 10 based Proton.

## Tested with

- GPU: Intel HD Graphics 4400 (Haswell), Mesa `hasvk`, Vulkan 1.2.354
- Proton: `proton-cachyos-10.0-sunset-slr-x86_64`
- Game: Drunken Goddess Reflux (Steam AppID 4150720), launch options
  `PROTON_DXVK_SAREK=1 %command%`

Before the patch the game log was full of:

```
warn:  D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX: not supported.
warn:  D3D11Texture2D::QueryInterface: Unknown interface query
warn:  9d8e1289-d7b3-465f-8126-250e349af85d
```

After the patch the game gets a working `IDXGIKeyedMutex` and the cutscenes
render correctly.

## How it works

`D3D11KeyedMutex` (see `src/d3d11/d3d11_keyed_mutex.{h,cpp}`) implements
`IDXGIKeyedMutex` with Win32 primitives:

- The state (current key) is shared between the exporting and the importing
  texture through a process-wide table keyed by the numeric value of the D3D11
  shared handle.
- A slim reader/writer lock protects the key and a condition variable is used
  to wait for it, so waiters for different keys are all woken on release
  (no lost wake-ups).
- `AcquireSync(key, timeout)` waits until the published key matches and the
  mutex is not held, then takes ownership; a second acquire by the same
  object returns `DXGI_ERROR_INVALID_CALL`, matching Windows behaviour.
  `ReleaseSync(key)` publishes the new key, drops ownership and wakes every
  waiter. Before releasing, the immediate context is drained for the shared
  image so the next owner cannot read the texture before the GPU finished
  writing it.
- The state is reference counted and freed with the last texture using it, so
  a recycled handle always starts from key 0 again.
- Waits longer than five seconds are logged with the wanted and the current
  key, which makes deadlocks easy to spot in the Proton log.

`D3D11CommonTexture` creates the mutex for textures with
`D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` and exposes it through
`D3D11Texture2D::QueryInterface`.

## Building

Requirements:

- meson and ninja
- [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw) Linux toolchain,
  **MSVCRT** variant (the UCRT variant imports `api-ms-win-crt-*` DLLs that
  Wine does not provide)
- [glslang](https://github.com/KhronosGroup/glslang) binaries
- Vulkan-Headers checked out at `include/vulkan` and SPIRV-Headers at
  `include/spirv` (upstream git submodules, not shipped in the release tarball)

```sh
export PATH=/path/to/llvm-mingw/bin:/path/to/glslang/bin:$PATH
meson setup build --cross-file=build-win64-llvm.txt \
  --buildtype=release -Denable_ddraw=false -Denable_d3d8=false -Denable_d3d9=false
ninja -C build
```

## Installing

Copy `dist/x86_64-windows/d3d11.dll` and `dist/x86_64-windows/dxgi.dll` (or
your own build) into:

```
<Proton>/files/lib/wine/dxvk-sarek/x86_64-windows/
```

Then set `PROTON_DXVK_SAREK=1` in the game's launch options.

## Debugging

- `DXVK_KEYED_MUTEX_LOG=1` logs every keyed mutex create, acquire and release
  with the shared handle, instance, wanted and current key, ownership and
  result. Use it together with `PROTON_LOG=1`.
- Waits longer than five seconds are always logged as a warning with the
  wanted and the current key, which makes deadlocks easy to spot.

## Tests

`src/tests/keyed_mutex_test.cpp` is a CPU-only concurrency test for the keyed
mutex state machine: initial key, ownership, double acquire, illegal release,
zero/finite/infinite timeouts, blocking handoff, lost wake-ups, handle reuse,
destruction while owned, concurrent state lookup and the drain callback. It
is built together with the DLLs and can be run under Wine:

```sh
meson setup build --cross-file=build-win64-llvm.txt --buildtype=release \
  -Db_lto=true -Denable_ddraw=false -Denable_d3d8=false -Denable_d3d9=false
ninja -C build
wine build/src/tests/keyed_mutex_test.exe
```

The test binary is a Windows executable, so the meson test harness is not
used; it has to be run under Wine.

## Limitations

- The keyed mutex is CPU-side only. It orders the threads and drains the
  immediate context before a release, but it does not use a real D3DKMT keyed
  mutex or a shared Vulkan fence.
- The shared state is process-local: textures in different processes do not
  share a keyed mutex.
- An abandoned mutex (owner destroyed while holding it) is handed to the next
  acquirer with `WAIT_ABANDONED`; callers are expected to recreate the shared
  resource, as documented by Microsoft.

## License

Distributed under the same zlib license as upstream DXVK and DXVK-Sarek, see
[LICENSE](LICENSE). This repository is an altered version of DXVK-Sarek; the
modifications are described in the git history.

# agent_ffi C++ Skeleton (Windows)

This is a minimal starter you can modify while learning the Rust `agent_ffi` flow.

## What it does

`src/main.cpp` shows the baseline sequence:

1. `agent_ffi_init()`
2. `agent_config_new()` + config setters
3. `agent_build()`
4. `agent_set_event_callback()`
5. `agent_initialize()`
6. `agent_get_all_connections()`
7. `agent_create_oob_invitation()`
8. `agent_free()` + `agent_ffi_shutdown()`

## Prerequisites

- Rust side already built (your existing script):
  - `D:\Ajna\practice_agent__ffi\build_agent_ffi.cmd`
- FFI artifacts staged in Chromium path (already in your setup):
  - `D:\Ajna\ajna-browser-core\third_party\ajna_ffi\include\agent_ffi.h`
  - `D:\Ajna\ajna-browser-core\third_party\ajna_ffi\lib\windows\agent_ffi.dll.lib`
  - `D:\Ajna\ajna-browser-core\third_party\ajna_ffi\lib\windows\agent_ffi.dll`

## Build

From this folder:

```powershell
cd D:\Ajna\practice_agent__ffi\cpp_skeleton
cmake -S . -B build
cmake --build build --config Release
```

## Run

```powershell
.\build\Release\agent_ffi_starter.exe
```

`CMakeLists.txt` copies `agent_ffi.dll` next to the executable automatically.

## Path override

If your `third_party/ajna_ffi` is somewhere else:

```powershell
cmake -S . -B build -DAJNA_FFI_ROOT="D:/your/path/to/third_party/ajna_ffi"
```

## Notes

- In Rust, `agent_build()` consumes the config pointer. Do not free config after successful build.
- Event callback strings are freed in the sample callback to match current Rust event allocation behavior.

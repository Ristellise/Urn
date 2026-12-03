# ABI, Memory & Runtime Internals

This document summarizes the invariants that keep Windows PE64 and PE32 binaries running directly inside Urn's single 64-bit host process without Wine or containers.

---

## 1. PE64 & PE32 Loading (`src/pe/`, `src/win32/runtime.cpp`)

- **PE32+ (64-bit):** Mapped via `mmap` (preferring preferred `ImageBase`, relocating via `.reloc` if taken). Static `.tls` directories are assigned sequential slot indices (`next_tls_slot_`), written into each module's `_tls_index`, and lazily allocated per thread in `Runtime::init_thread_static_tls`.
- **PE32 (32-bit x86):** Mapped strictly below 2 GB (`0x00400000..0x7FFF0000`) via `lowmem32` (`MAP_32BIT` / explicit low-address probing). Readable PE32 sections receive `PROT_EXEC` to match Windows x86 `OptIn` DEP semantics for legacy/packed DLLs.
- **`VirtualProtect`:** Both 64-bit (`k32_mem.cpp`) and 32-bit (`wow32_bridge.cpp`) query `/proc/self/maps` to return the true prior Win32 `PAGE_*` constant in `lpflOldProtect` (critical for self-patching/detouring DLLs that round-trip `oldProtect`).

## 2. Calling Conventions & Thunking

### 64-bit (`x86_64` Host)
- Guest code uses the **Microsoft x64 ABI** (`RCX, RDX, R8, R9`, `XMM0..3`, 32-byte shadow space, callee-saved `RDI, RSI, XMM6..15`).
- Host shims are marked `URN_MS_ABI` (`__attribute__((ms_abi))` on `x86_64`), allowing direct zero-overhead calls from guest IATs without marshaling stubs.
- **UTF-16 strings:** Always `char16_t*` (`LPCWSTR` / `LPWSTR`), never 4-byte Linux `wchar_t*`.

### 32-bit (`wow32` Compat Mode on `x86_64` Host)
- Runs in real hardware 32-bit compatibility mode (`CS=0x23`) inside the 64-bit host process via far-jump trampolines (`src/cpu/win32_thunk.cpp`).
- Every 32-bit import resolves to a 16-byte trampoline (`push imm32; jmp g_thunk_stub32`) allocated in `< 2 GB` memory (`alloc_win32_thunk_trampoline`).
- **Handle & Pointer Safety:** All 32-bit guest heaps, stacks, COM proxies, and out-buffers live strictly `< 2 GB` via `lowmem32`. Host 64-bit `HANDLE`s are mapped to 32-bit handles via `wrap_h32()` / `unwrap_h32()`.
- **Calling convention verification:** Every `reg32_fwd` / `reg32_custom` entry specifies exact `stdcall` 4-byte stack arg count (`pop_bytes = nargs * 4`), verified against `/usr/include/wine/windows` via `clang -target i686-pc-windows-gnu`.

## 3. TEB / PEB, SEH & BoehmGC (`src/cpu/`)

- **Win64 TEB (`win64_ctx.cpp`):** Bound to `GS:` via `arch_prctl(ARCH_SET_GS)` (Linux `x86_64`). Stores `Self` (`gs:[0x30]`), `PEB` (`gs:[0x60]`), `LastErrorValue` (`gs:[0x68]`), `TlsSlots`, `ThreadLocalStoragePointer`, and `Wow32*` bridge save slots (`gs:[0x1680..0x16b8]`).
- **Win32 TEB (`win32_ctx.cpp`):** Allocated `< 2 GB` and bound to `FS:` via `SYS_modify_ldt` LDT descriptors (slot 1..511), with `fs:[0]` SEH chain, `fs:[0x18]` self-pointer, `fs:[0x2c]` `ThreadLocalStoragePointer`, and `fs:[0x30]` `PEB32`.
- **Win64 SEH (`win64_seh.cpp`):** Full `.pdata`/`.xdata` table-based unwinder (`RtlVirtualUnwind`, `RtlUnwindEx`, `RaiseException`, `STATUS_UNWIND_CONSOLIDATE`) supporting MSVC C++ and IL2CPP C# exceptions.
- **Win32 SEH (`win32_seh.cpp`):** Walks the `fs:[0]` `EXCEPTION_REGISTRATION_RECORD` chain on hardware faults and `RaiseException`.
- **BoehmGC (`k32_gc_ctx.cpp`):** `SuspendThread` / `ResumeThread` / `GetThreadContext` implemented via `pthread_sigqueue(SIGRTMIN+5)` + `ucontext_t` $\rightarrow$ Win64 `CONTEXT` snapshots.

## 4. Concurrency & Lock Ordering

- **Strict mutex hierarchy:** `Runtime::mtx_` $\rightarrow$ `g_w32_mtx`. Never call `Runtime::instance()` while holding `g_w32_mtx`.
- **No locks across guest execution:** Always release `Runtime::mtx_` before running guest `DllMain`, static TLS callbacks, `WNDPROC`, or `Enum*` callbacks.
- **Thread startup:** Publish `tid_ready` before calling `init_current_thread_teb()` / `init_thread_static_tls()` so `DllMain` $\rightarrow$ `CreateThread` never deadlocks.

## 5. Virtual Filesystem & Save Isolation (`src/vfs/`)

- Game directories are **strictly read-only**.
- `C:\Game\` maps to the host game directory for reads, and redirects all writes/deletes/renames (`_game_overlay/` copy-on-write) into `<save_root>/_game_overlay/`.
- `C:\Users\Urn\AppData\...` and `C:\Users\Urn\Documents\...` map into `<save_root>/`.
- `HKCU` registry values persist to `<save_root>/registry.bin`.
- `C:\Windows\Fonts\` aliases Windows font names (`Arial`, `Segoe UI`, `Meiryo`, `MS Gothic`, etc.) to host Linux/Android TTF/OTF fonts via SFNT `name`-table + `OS/2.usWeightClass` matching (`src/vfs/font_alias.cpp`).

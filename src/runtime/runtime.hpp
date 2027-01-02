#pragma once

#include "cpu/exec_backend.hpp"
#include "cpu/win64_ctx.hpp"
#include "pe/pe_loader.hpp"
#include "ashes/vfs/vfs.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace urn::cpu { struct Guest32Regs; }

namespace urn::win32 {

// Defined in wow32_bridge.cpp; registers a 32-bit stdcall -> 64-bit ms_abi forwarder or custom adapter safely.
void reg32_fwd_from_both(std::string_view dll, std::string_view fn, uint32_t nargs, bool ret64);
void reg32_custom_from_both(std::string_view dll, std::string_view fn, uint32_t nargs,
                            uint32_t (*impl)(const uint32_t*, cpu::Guest32Regs*));
void set_guest32_edx(cpu::Guest32Regs* regs, uint32_t hi);
uint32_t intern_low32_cstr(const char* s);

namespace detail {

// Compile-time safety check for automatic 32-bit stdcall -> 64-bit ms_abi forwarding.
template <typename T>
struct IsSafeFwd32Arg {
  using U = std::remove_cv_t<T>;
  static constexpr bool value =
      ((std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) <= 4) ||
      (std::is_pointer_v<U> && !std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<U>>>);
};

// Compile-time auto-marshaling traits for `register_api_both<&fn>` / `register_api_both_cdecl<&fn>`:
// Supports 1-dword ints/enums, 2-dword 64-bit ints/enums, single pointers T*, float (1 dword),
// double (2 dwords), and mutable T** out-parameters (HANDLE*, void**, LPSTR*, LPWSTR*, etc.)!
template <typename T>
struct AutoArg32 {
  using U = std::remove_cv_t<T>;
  static constexpr bool is_int32 = (std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) <= 4;
  static constexpr bool is_int64 = (std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) == 8;
  static constexpr bool is_float = std::is_same_v<U, float>;
  static constexpr bool is_double = std::is_same_v<U, double>;
  static constexpr bool is_ptr1 =
      std::is_pointer_v<U> && !std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<U>>>;
  static constexpr bool is_ptr2_out =
      std::is_pointer_v<U> &&
      std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<U>>> &&
      !std::is_const_v<std::remove_pointer_t<U>> &&
      !std::is_pointer_v<std::remove_cv_t<std::remove_pointer_t<std::remove_pointer_t<U>>>>;

  static constexpr bool supported = is_int32 || is_int64 || is_float || is_double || is_ptr1 || is_ptr2_out;
  static constexpr bool needs_thunk = is_int64 || is_float || is_double || is_ptr2_out;
  static constexpr uint32_t slots = (is_double || is_int64) ? 2u : 1u;
};

template <typename T>
struct AutoArgHolder32 {
  using Trait = AutoArg32<T>;
  using U = std::remove_cv_t<T>;

  struct Empty {};
  using StorageT = std::conditional_t<Trait::is_ptr2_out, std::remove_pointer_t<U>, U>;

  StorageT val{};
  uint32_t* guest_slot = nullptr;

  explicit AutoArgHolder32(const uint32_t* a) {
    if constexpr (Trait::is_int32) {
      val = static_cast<U>(a[0]);
    } else if constexpr (Trait::is_int64) {
      uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
      val = static_cast<U>(bits);
    } else if constexpr (Trait::is_ptr1) {
      val = reinterpret_cast<U>(static_cast<uintptr_t>(a[0]));
    } else if constexpr (Trait::is_float) {
      val = std::bit_cast<float>(a[0]);
    } else if constexpr (Trait::is_double) {
      uint64_t bits = static_cast<uint64_t>(a[0]) | (static_cast<uint64_t>(a[1]) << 32);
      val = std::bit_cast<double>(bits);
    } else if constexpr (Trait::is_ptr2_out) {
      if (a[0] != 0) {
        guest_slot = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(a[0]));
        val = reinterpret_cast<StorageT>(static_cast<uintptr_t>(*guest_slot));
      }
    }
  }

  T get() {
    if constexpr (Trait::is_ptr2_out) {
      return guest_slot ? &val : nullptr;
    } else {
      return val;
    }
  }

  void write_back() const {
    if constexpr (Trait::is_ptr2_out) {
      if (guest_slot) {
        *guest_slot = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(val));
      }
    }
  }
};

template <typename... Args>
constexpr std::array<uint32_t, sizeof...(Args) + 1> compute_arg_offsets32() {
  std::array<uint32_t, sizeof...(Args) + 1> off{};
  uint32_t cur = 0;
  size_t i = 0;
  ((off[i++] = cur, cur += AutoArg32<Args>::slots), ...);
  off[sizeof...(Args)] = cur;
  return off;
}

template <auto Fn64, typename Ret, typename... Args, size_t... Is>
uint32_t invoke_auto32_impl(const uint32_t* a, cpu::Guest32Regs* regs,
                            Ret (URN_MS_ABI *)(Args...), std::index_sequence<Is...>) {
  constexpr auto kOff = compute_arg_offsets32<Args...>();
  std::tuple<AutoArgHolder32<Args>...> holders{AutoArgHolder32<Args>(a + kOff[Is])...};
  if constexpr (std::is_void_v<Ret>) {
    Fn64(std::get<Is>(holders).get()...);
    (std::get<Is>(holders).write_back(), ...);
    return 0u;
  } else {
    Ret r = Fn64(std::get<Is>(holders).get()...);
    (std::get<Is>(holders).write_back(), ...);
    if constexpr (std::is_same_v<std::remove_cv_t<Ret>, const char*>) {
      uintptr_t p = reinterpret_cast<uintptr_t>(r);
      return (p >= 0x80000000ULL) ? intern_low32_cstr(r) : static_cast<uint32_t>(p);
    } else if constexpr (std::is_pointer_v<std::remove_cv_t<Ret>>) {
      return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(r));
    } else if constexpr (sizeof(Ret) == 8) {
      uint64_t u = static_cast<uint64_t>(r);
      set_guest32_edx(regs, static_cast<uint32_t>(u >> 32));
      return static_cast<uint32_t>(u & 0xFFFFFFFFu);
    } else {
      return static_cast<uint32_t>(r);
    }
  }
}

template <auto Fn64, typename Ret, typename... Args>
uint32_t auto_thunk32_entry(const uint32_t* a, cpu::Guest32Regs* regs) {
  return invoke_auto32_impl<Fn64>(a, regs, Fn64, std::index_sequence_for<Args...>{});
}

template <typename R>
struct IsSafeFwd32Ret {
  using U = std::remove_cv_t<R>;
  static constexpr bool value =
      ((std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) <= 8) ||
      std::is_pointer_v<U>;
  static constexpr bool ret64 =
      (std::is_integral_v<U> || std::is_enum_v<U>) && sizeof(U) == 8;
};

template <>
struct IsSafeFwd32Ret<void> {
  static constexpr bool value = true;
  static constexpr bool ret64 = false;
};

} // namespace detail

enum class StubBehavior : uint8_t {
  AbortOnCall = 0, // Logs [UNIMPLEMENTED] with caller RIP + args and exits cleanly
  ReturnZero  = 1, // Logs [STUB->0] once and returns 0
  ReturnOne   = 2, // Logs [STUB->1] once and returns 1
};

enum class ApiStatus : uint8_t {
  Missing     = 0,
  SoftStub    = 1,
  Implemented = 2,
};

struct StubRecord {
  std::string dll_name;
  std::string func_name;
  StubBehavior behavior = StubBehavior::AbortOnCall;
  uint32_t call_count = 0;
};

struct LaunchTarget {
  std::filesystem::path root_dir;
  std::filesystem::path main_exe;
  std::string company_name;
  std::string product_name;
  std::string save_id; // Collision-free human-readable save directory name (<slug>-<8hex>)
  pe::Arch arch = pe::Arch::Unknown;
};

// Computes a collision-free, human-readable save directory name (<slug>-<8hex>)
// shared by urn-run, urn-inspect, and Android JNI.
std::string compute_save_id(const std::filesystem::path& root_dir,
                            const std::filesystem::path& main_exe,
                            const std::string& product_name);

// Writes compact urn_meta.json metadata into the resolved save directory.
void write_save_metadata(const std::filesystem::path& save_dir, const LaunchTarget& tgt);

// Effective logical CPU count exposed to the guest (honors URN_CPU_CORES and caps
// emulated ARM64 hosts to min(host_cores, 4) to prevent spinning worker contention).
unsigned effective_guest_cores(unsigned max_cap = 64u);

// Resolves either a game folder or a specific `.exe` path into a LaunchTarget
// without engine heuristics or recursive DLL import scanning.
std::optional<LaunchTarget> resolve_launch_target(const std::filesystem::path& folder_or_exe,
                                                  std::string* err_out = nullptr);

class Runtime {
public:
  static Runtime& instance();

  vfs::VirtualFilesystem vfs;

  void init(const std::filesystem::path& game_dir,
            const std::filesystem::path& save_dir,
            const std::string& company,
            const std::string& product,
            const std::filesystem::path& main_exe_path,
            bool is_32bit = false);

  bool is_32bit_process() const { return is_32bit_process_; }

  // Registers all built-in Win32/DXVK/WASAPI/MF shims without touching VFS/SDL (for urn-inspect).
  void init_for_audit();

  // Queries whether `dll_name!func_name` is Implemented, SoftStub, or Missing.
  ApiStatus query_api_status(std::string_view dll_name, std::string_view func_name) const;

  // Returns true if Urn has at least one registered shim for the normalized DLL name.
  bool has_dll_handler(std::string_view dll_name) const;

  // Registers a host C++ `ms_abi` Win32 API implementation for `<dll_lower>!<func_name>`.
  void register_api(std::string_view dll_name, std::string_view func_name, void* fn_ptr);
  void register_api_marshaled(std::string_view dll_name,
                              std::string_view func_name,
                              void* fn_ptr,
                              cpu::Win64MarshalFn marshaler);

  // Typed overload: automatically generates a zero-libffi Win64->ARM64 marshaler at compile time!
  template <typename Ret, typename... Args>
  void register_api(std::string_view dll_name,
                    std::string_view func_name,
                    Ret (URN_MS_ABI *fn)(Args...)) {
    using FnPtr = Ret (URN_MS_ABI *)(Args...);
    register_api_marshaled(dll_name, func_name,
                           reinterpret_cast<void*>(fn),
                           &cpu::win64_marshal_trampoline<FnPtr, Ret, Args...>);
  }

  // Registers BOTH Win64 (URN_MS_ABI + ARM64 FEX marshaler) AND Win32 (stdcall) in one call,
  // automatically generating a compile-time 32-bit marshaling thunk for int64/uint64, float,
  // double, const char* returns, T** out-params, >10 args, and 64-bit returns!
  template <auto Fn64>
  void register_api_both(std::string_view dll_name, std::string_view func_name) {
    register_api_both_nttp<Fn64, false>(dll_name, dll_name, func_name, Fn64);
  }
  template <auto Fn64>
  void register_api_both(std::string_view dll64, std::string_view dll32, std::string_view func_name) {
    register_api_both_nttp<Fn64, false>(dll64, dll32, func_name, Fn64);
  }

  // Registers BOTH Win64 (URN_MS_ABI) AND Win32 (__cdecl, caller cleans stack) in one call!
  // Ideal for C/Steamworks/CRT flat exports (e.g. steam_api64.dll + steam_api.dll).
  template <auto Fn64>
  void register_api_both_cdecl(std::string_view dll_name, std::string_view func_name) {
    register_api_both_nttp<Fn64, true>(dll_name, dll_name, func_name, Fn64);
  }
  template <auto Fn64>
  void register_api_both_cdecl(std::string_view dll64, std::string_view dll32, std::string_view func_name) {
    register_api_both_nttp<Fn64, true>(dll64, dll32, func_name, Fn64);
  }

  // Registers BOTH Win64 (URN_MS_ABI + ARM64 FEX marshaler) AND Win32 (stdcall -> 64-bit forwarder)
  // in one call, with compile-time safety checks rejecting T** out-params, 64-bit/float args, etc.
  template <typename Ret, typename... Args>
  void register_api_both(std::string_view dll_name,
                         std::string_view func_name,
                         Ret (URN_MS_ABI *fn)(Args...)) {
    static_assert((detail::IsSafeFwd32Arg<Args>::value && ...),
                  "register_api_both: parameter type is not 1-dword Win32 stdcall safe "
                  "(use register_api_both<&fn>(dll, name) for float/double/T** auto-marshaling, "
                  "or register_api_with_32 for differing 32/64-bit struct layouts)");
    static_assert(detail::IsSafeFwd32Ret<Ret>::value,
                  "register_api_both: return type is not Win32 stdcall safe");
    register_api(dll_name, func_name, fn);
    reg32_fwd_from_both(dll_name, func_name, static_cast<uint32_t>(sizeof...(Args)),
                        detail::IsSafeFwd32Ret<Ret>::ret64);
  }

  // Registers BOTH Win64 (URN_MS_ABI) AND a custom 32-bit stdcall adapter in one atomic call
  // for APIs with T** out-params, 64-bit arguments, or differing 32/64-bit struct layouts.
  template <typename Ret, typename... Args>
  void register_api_with_32(std::string_view dll_name,
                            std::string_view func_name,
                            Ret (URN_MS_ABI *fn64)(Args...),
                            uint32_t nargs32,
                            uint32_t (*fn32)(const uint32_t*, cpu::Guest32Regs*)) {
    register_api(dll_name, func_name, fn64);
    reg32_custom_from_both(dll_name, func_name, nargs32, fn32);
  }

  // Enumerates all live registered 64-bit Win32 APIs (dll_lower, func_name) for parity audits.
  std::vector<std::pair<std::string, std::string>> list_registered_apis() const;

  // Registers a safe non-fatal stub policy for harmless telemetry/desktop-only APIs.
  void register_soft_stub(std::string_view dll_name,
                          std::string_view func_name,
                          StubBehavior behavior);

  // Registers a host data symbol (e.g., msvcrt!_acmdln) directly into guest IAT / GetProcAddress.
  void register_data_api(std::string_view dll_name,
                         std::string_view func_name,
                         void* storage);

  // Forces a DLL name (e.g. `steam_api64.dll`) to always resolve to Urn's built-in
  // synthetic module even when a copy of the DLL exists on disk in the game folder.
  void register_forced_builtin_dll(std::string_view dll_name);

  // Binds a synthetic OS DLL (e.g. 32-bit `kernel32.dll`) to a real in-memory PE header/export image.
  void set_synthetic_dll_image(std::string_view dll_name, uint8_t* base, size_t size);

  // Loads (or returns already-loaded) PE module or synthetic OS DLL.
  // If `run_dll_main` is true, initializes static TLS and runs DllMain(DLL_PROCESS_ATTACH).
  pe::LoadedModule* load_module(std::string_view name_or_path, bool run_dll_main = true);

  pe::LoadedModule* find_loaded_module(std::string_view name_or_path);
  pe::LoadedModule* find_module_by_handle(void* hmodule);
  pe::LoadedModule* find_module_containing_address(uint64_t addr);
  std::vector<pe::LoadedModule*> list_loaded_modules();

  // Resolves an export from a module for GUEST execution (returns x86_64 FEX thunk on ARM64).
  void* get_proc_address(pe::LoadedModule* mod,
                         std::string_view func_name,
                         uint16_t ordinal = 0,
                         bool by_ordinal = false,
                         bool allow_stub = false);

  // Resolves the raw native host C++ function pointer (safe to call directly from host C++ on ARM64!).
  void* get_host_proc_address(std::string_view dll_name, std::string_view func_name);
  // Resolves the guest-callable x86_64 thunk/trampoline (safe to pass to call_guest64 on both x86_64 & FEX ARM64!).
  void* get_guest_proc_address(std::string_view dll_name, std::string_view func_name);

  // Allocates & initializes per-thread static `.tls` blocks for all loaded PE modules
  // into `teb->ThreadLocalStoragePointer`.
  void init_thread_static_tls(cpu::Win64TEB* teb);

  // Dispatches DLL_THREAD_ATTACH / DLL_THREAD_DETACH to static `.tls` callbacks and DllMain.
  void notify_thread_attach();
  void notify_thread_detach();

  // Formats an address as "<Module>+0xRVA" if inside a loaded PE image.
  std::string format_guest_address(uint64_t addr);
  std::vector<std::string> format_loaded_modules();

  const std::string& cmdline_utf8() const { return cmdline_utf8_; }
  const std::u16string& cmdline_utf16() const { return cmdline_utf16_; }
  pe::LoadedModule* main_module() const { return main_module_; }

  void set_host_argv(int argc, char** argv);
  void append_guest_args(const std::vector<std::string>& args);
  void set_dll_directory(const std::filesystem::path& dir);
  void add_dll_directory(const std::filesystem::path& dir);
  void set_main_exe_override(const std::filesystem::path& host_exe, std::string_view win_name);
  void queue_chain_launch(const std::filesystem::path& host_exe, std::string_view win_name);
  [[noreturn]] void exit_or_chain_launch(int code);

  // Invoked by generated assembly trampolines when an unimplemented Win32 API is called!
  uint64_t handle_stub_call(uint32_t stub_id,
                            uint64_t ret_rip,
                            uint64_t rcx,
                            uint64_t rdx,
                            uint64_t r8,
                            uint64_t r9);

private:
  Runtime() = default;

  template <auto Fn64, bool IsCdecl32, typename Ret, typename... Args>
  void register_api_both_nttp(std::string_view dll64,
                              std::string_view dll32,
                              std::string_view func_name,
                              Ret (URN_MS_ABI *)(Args...)) {
    static_assert((detail::AutoArg32<Args>::supported && ...),
                  "register_api_both<Fn64>: unsupported parameter type for automatic 32-bit marshaling "
                  "(use register_api_with_32 for differing 32/64-bit struct layouts)");
    static_assert(detail::IsSafeFwd32Ret<Ret>::value,
                  "register_api_both<Fn64>: return type is not Win32 safe");
    register_api(dll64, func_name, Fn64);
    constexpr auto kOff = detail::compute_arg_offsets32<Args...>();
    constexpr uint32_t kTotalSlots = IsCdecl32 ? 0u : kOff[sizeof...(Args)];
    constexpr bool kNeedsThunk =
        IsCdecl32 || (detail::AutoArg32<Args>::needs_thunk || ...) ||
        (sizeof...(Args) > 10) ||
        std::is_same_v<std::remove_cv_t<Ret>, const char*>;
    if constexpr (!kNeedsThunk) {
      reg32_fwd_from_both(dll32, func_name, kTotalSlots, detail::IsSafeFwd32Ret<Ret>::ret64);
    } else {
      reg32_custom_from_both(dll32, func_name, kTotalSlots,
                             &detail::auto_thunk32_entry<Fn64, Ret, Args...>);
    }
  }

  std::string normalize_dll_key(std::string_view raw_name) const;
  pe::LoadedModule* ensure_synthetic_dll(const std::string& dll_lower);
  void* create_stub_trampoline(const std::string& dll_lower,
                               const std::string& func_name,
                               StubBehavior behavior);
  bool initialize_module_tls_and_entry(pe::LoadedModule* mod);

  std::recursive_mutex mtx_;
  std::vector<std::unique_ptr<pe::LoadedModule>> modules_;
  std::vector<pe::LoadedModule*> pending_dll_init_;
  std::unordered_map<std::string, pe::LoadedModule*> modules_by_name_;
  std::unordered_map<void*, pe::LoadedModule*> modules_by_base_;

  // Registered host Win32 APIs: dll_lower -> (func_name -> guest-callable fn_ptr)
  std::unordered_map<std::string, std::unordered_map<std::string, void*>> api_table_;
  // Raw native host C++ pointers: dll_lower -> (func_name -> host fn_ptr)
  std::unordered_map<std::string, std::unordered_map<std::string, void*>> host_api_table_;
  std::unordered_map<std::string, std::unordered_map<std::string, StubBehavior>> soft_stubs_;
  std::unordered_set<std::string> forced_builtin_dlls_;

  // Executable trampoline arena for synthesized stubs
  uint8_t* stub_exec_page_ = nullptr;
  size_t   stub_exec_capacity_ = 0;
#if defined(URN_HOST_X86_64) && !defined(URN_FORCE_FEX_BACKEND)
  size_t   stub_exec_used_ = 0;
#endif
  std::vector<StubRecord> stub_records_;
  std::unordered_map<std::string, void*> stub_cache_;

  uint32_t next_tls_slot_ = 0;
  pe::LoadedModule* main_module_ = nullptr;
  bool is_32bit_process_ = false;

  std::string cmdline_utf8_;
  std::u16string cmdline_utf16_;
  std::vector<std::string> host_argv_;
  std::filesystem::path main_exe_override_;
  std::string main_exe_override_win_name_;
  std::filesystem::path dll_dir_;
  std::vector<std::filesystem::path> extra_dll_dirs_;
  std::filesystem::path pending_chain_exe_;
  std::string pending_chain_win_name_;
};

// Built-in subsystem registrars
void register_kernel32_apis(Runtime& rt);
void register_misc_apis(Runtime& rt);

} // namespace urn::win32

#include "runtime/win32_types.hpp"
#include "runtime/lowmem32.hpp"
#include "ashes/kernel/object_table.hpp"
#include "ashes/kernel/thread_mgr.hpp"
#include "common/utf.hpp"
#include "common/win_clock.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace urn::win32 {

void register_k32_cs_srw(Runtime& rt);

bool get_thread_pthread(HANDLE h, pthread_t* out_pt, bool* is_start_suspended) {
  return kernel::get_guest_thread_pthread(h, out_pt, is_start_suspended);
}

namespace {

std::string sync_name_w(LPCWSTR nm) {
  return utf::wstr_to_utf8(nm);
}
std::string sync_name_a(LPCSTR nm) {
  return nm ? utf::ansi_to_utf8(nm) : std::string{};
}

URN_MS_ABI HANDLE k32_CreateEventW(void*, BOOL manual_reset, BOOL initial_state, LPCWSTR nm) {
  bool existed = false;
  HANDLE h = kernel::create_event(manual_reset != 0, initial_state != 0, sync_name_w(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_CreateEventA(void*, BOOL mr, BOOL is, LPCSTR nm) {
  bool existed = false;
  HANDLE h = kernel::create_event(mr != 0, is != 0, sync_name_a(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_CreateEventExW(void*, LPCWSTR nm, DWORD flags, DWORD) {
  bool existed = false;
  HANDLE h = kernel::create_event((flags & 1u) != 0, (flags & 2u) != 0, sync_name_w(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_CreateEventExA(void*, LPCSTR nm, DWORD flags, DWORD) {
  bool existed = false;
  HANDLE h = kernel::create_event((flags & 1u) != 0, (flags & 2u) != 0, sync_name_a(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_OpenEventW(DWORD, BOOL, LPCWSTR nm) {
  HANDLE h = kernel::open_event(sync_name_w(nm));
  if (!h) cpu::set_last_error(kErrorFileNotFound);
  return h;
}
URN_MS_ABI HANDLE k32_OpenEventA(DWORD, BOOL, LPCSTR nm) {
  HANDLE h = kernel::open_event(sync_name_a(nm));
  if (!h) cpu::set_last_error(kErrorFileNotFound);
  return h;
}
URN_MS_ABI BOOL k32_SetEvent(HANDLE h)   { return kernel::set_event(h) ? 1 : 0; }
URN_MS_ABI BOOL k32_ResetEvent(HANDLE h) { return kernel::reset_event(h) ? 1 : 0; }
URN_MS_ABI BOOL k32_PulseEvent(HANDLE h) { return kernel::pulse_event(h) ? 1 : 0; }

URN_MS_ABI HANDLE k32_CreateMutexW(void*, BOOL initial_owner, LPCWSTR nm) {
  bool existed = false;
  HANDLE h = kernel::create_event(false, initial_owner == 0, sync_name_w(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_CreateMutexA(void*, BOOL io, LPCSTR nm) {
  bool existed = false;
  HANDLE h = kernel::create_event(false, io == 0, sync_name_a(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_OpenMutexW(DWORD, BOOL, LPCWSTR nm) {
  HANDLE h = kernel::open_event(sync_name_w(nm));
  if (!h) cpu::set_last_error(kErrorFileNotFound);
  return h;
}
URN_MS_ABI HANDLE k32_OpenMutexA(DWORD, BOOL, LPCSTR nm) {
  HANDLE h = kernel::open_event(sync_name_a(nm));
  if (!h) cpu::set_last_error(kErrorFileNotFound);
  return h;
}
URN_MS_ABI BOOL k32_ReleaseMutex(HANDLE h) { return kernel::set_event(h) ? 1 : 0; }

URN_MS_ABI HANDLE k32_CreateSemaphoreExW(void*, LONG init_c, LONG max_c, LPCWSTR nm, DWORD, DWORD) {
  bool existed = false;
  HANDLE h = kernel::create_semaphore(init_c, max_c, sync_name_w(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_CreateSemaphoreW(void* sa, LONG init_c, LONG max_c, LPCWSTR nm) {
  return k32_CreateSemaphoreExW(sa, init_c, max_c, nm, 0, 0);
}
URN_MS_ABI HANDLE k32_CreateSemaphoreA(void*, LONG init_c, LONG max_c, LPCSTR nm) {
  bool existed = false;
  HANDLE h = kernel::create_semaphore(init_c, max_c, sync_name_a(nm), &existed);
  cpu::set_last_error(existed ? kErrorAlreadyExists : 0);
  return h;
}
URN_MS_ABI HANDLE k32_OpenSemaphoreW(DWORD, BOOL, LPCWSTR nm) {
  HANDLE h = kernel::open_semaphore(sync_name_w(nm));
  if (!h) cpu::set_last_error(kErrorFileNotFound);
  return h;
}
URN_MS_ABI HANDLE k32_OpenSemaphoreA(DWORD, BOOL, LPCSTR nm) {
  HANDLE h = kernel::open_semaphore(sync_name_a(nm));
  if (!h) cpu::set_last_error(kErrorFileNotFound);
  return h;
}
URN_MS_ABI BOOL k32_ReleaseSemaphore(HANDLE h, LONG count, LONG* prev) {
  int32_t p = 0;
  bool ok = kernel::release_semaphore(h, count, &p);
  if (ok && prev) *prev = p;
  return ok ? 1 : 0;
}

URN_MS_ABI HANDLE k32_CreateWaitableTimerExW(void*, LPCWSTR, DWORD flags, DWORD) {
  return kernel::create_waitable_timer((flags & 1u) != 0);
}
URN_MS_ABI HANDLE k32_CreateWaitableTimerW(void* sa, BOOL mr, LPCWSTR nm) {
  return k32_CreateWaitableTimerExW(sa, nm, mr ? 1u : 0u, 0);
}
URN_MS_ABI BOOL k32_SetWaitableTimer(HANDLE h, const int64_t* due, LONG period_ms, void*, void*, BOOL) {
  return kernel::set_waitable_timer(h, due, static_cast<int32_t>(period_ms)) ? 1 : 0;
}
URN_MS_ABI BOOL k32_CancelWaitableTimer(HANDLE h) {
  return kernel::cancel_waitable_timer(h) ? 1 : 0;
}

URN_MS_ABI DWORD k32_WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL) {
  return kernel::wait_single(h, ms);
}
URN_MS_ABI DWORD k32_WaitForSingleObject(HANDLE h, DWORD ms) {
  return kernel::wait_single(h, ms);
}
URN_MS_ABI DWORD k32_WaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD ms, BOOL) {
  return kernel::wait_multiple(count, const_cast<void* const*>(handles), wait_all != 0, ms);
}
URN_MS_ABI DWORD k32_WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD ms) {
  return kernel::wait_multiple(count, const_cast<void* const*>(handles), wait_all != 0, ms);
}

URN_MS_ABI HANDLE k32_CreateThread(void*, SIZE_T, void* start_addr, LPVOID param, DWORD flags, DWORD* out_tid) {
  kernel::GuestThreadSpec spec{};
  spec.is_32bit = false;
  spec.start_va = reinterpret_cast<uint64_t>(start_addr);
  spec.param    = reinterpret_cast<uint64_t>(param);
  spec.create_suspended = (flags & 0x00000004u) != 0;
  uint32_t tid = 0;
  HANDLE h = kernel::create_guest_thread(spec, &tid);
  if (h && out_tid) *out_tid = tid;
  return h;
}

URN_MS_ABI DWORD k32_ResumeThread(HANDLE h) {
  DWORD gc_prev = 0;
  if (gc_resume_thread_handle(h, &gc_prev)) return gc_prev;
  return kernel::resume_guest_thread(h);
}

URN_MS_ABI DWORD k32_SuspendThread(HANDLE h) {
  return gc_suspend_thread_handle(h);
}

URN_MS_ABI DWORD k32_GetThreadId(HANDLE h) {
  return kernel::get_guest_thread_id(h);
}

URN_MS_ABI BOOL k32_GetExitCodeThread(HANDLE h, DWORD* out_code) {
  uint32_t c = 0;
  if (!kernel::get_guest_thread_exit_code(h, &c)) return 0;
  if (out_code) *out_code = c;
  return 1;
}

URN_MS_ABI BOOL k32_DuplicateHandle(HANDLE, HANDLE src, HANDLE, HANDLE* dst, DWORD, BOOL, DWORD) {
  if (!dst) return 0;
  if (src == kCurrentThreadPseudo) {
    *dst = kernel::duplicate_current_thread_handle();
    return 1;
  }
  if (void* nh = kernel::duplicate_object_handle_new(src)) {
    *dst = nh;
    return 1;
  }
  *dst = src;
  return 1;
}

URN_MS_ABI LONG k32_SetThreadDescription(HANDLE h, LPCWSTR desc) {
  if (!desc) return 0;
  if (reinterpret_cast<uintptr_t>(h) == 0xFFFFFFFEULL) h = kCurrentThreadPseudo;
  kernel::set_guest_thread_name(h, utf::wstr_to_utf8(desc));
  return 0;
}

URN_MS_ABI LONG k32_GetThreadDescription(HANDLE h, LPWSTR* out_desc) {
  if (!out_desc) return static_cast<LONG>(0x80070057u);
  std::u16string w = utf::utf8_to_utf16(kernel::get_guest_thread_name(h));
  auto* buf = static_cast<char16_t*>(low32_malloc((w.size() + 1) * sizeof(char16_t)));
  if (buf) std::memcpy(buf, w.data(), (w.size() + 1) * sizeof(char16_t));
  *out_desc = buf;
  return 0;
}

URN_MS_ABI void k32_Sleep(DWORD ms) {
  urn::ensure_low_timerslack();
  if (ms == 0) std::this_thread::yield();
  else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
URN_MS_ABI DWORD k32_SleepEx(DWORD ms, BOOL) { k32_Sleep(ms); return 0; }
URN_MS_ABI BOOL  k32_SwitchToThread()        { std::this_thread::yield(); return 1; }

} // namespace

HANDLE lookup_thread_handle_by_tid(DWORD os_tid) {
  return kernel::find_thread_handle_by_tid(os_tid);
}

void on_current_thread_exit(DWORD exit_code) {
  kernel::on_current_guest_thread_exit(exit_code);
}

bool close_sync_handle(HANDLE h) {
  return kernel::close_object_handle(h);
}

void register_k32_sync(Runtime& rt) {
  register_k32_cs_srw(rt);
  URN_REG_K32(rt, "CreateEventW",             k32_CreateEventW);
  URN_REG_K32(rt, "CreateEventA",             k32_CreateEventA);
  URN_REG_K32(rt, "CreateEventExW",           k32_CreateEventExW);
  URN_REG_K32(rt, "CreateEventExA",           k32_CreateEventExA);
  URN_REG_K32(rt, "OpenEventW",               k32_OpenEventW);
  URN_REG_K32(rt, "OpenEventA",               k32_OpenEventA);
  URN_REG_K32(rt, "CreateMutexW",             k32_CreateMutexW);
  URN_REG_K32(rt, "CreateMutexA",             k32_CreateMutexA);
  URN_REG_K32(rt, "OpenMutexW",               k32_OpenMutexW);
  URN_REG_K32(rt, "OpenMutexA",               k32_OpenMutexA);
  URN_REG_K32(rt, "ReleaseMutex",             k32_ReleaseMutex);
  URN_REG_K32(rt, "CreateSemaphoreW",         k32_CreateSemaphoreW);
  URN_REG_K32(rt, "CreateSemaphoreA",         k32_CreateSemaphoreA);
  URN_REG_K32(rt, "CreateSemaphoreExW",       k32_CreateSemaphoreExW);
  URN_REG_K32(rt, "OpenSemaphoreW",           k32_OpenSemaphoreW);
  URN_REG_K32(rt, "OpenSemaphoreA",           k32_OpenSemaphoreA);
  URN_REG_K32(rt, "ReleaseSemaphore",         k32_ReleaseSemaphore);
  URN_REG_K32(rt, "CreateWaitableTimerW",     k32_CreateWaitableTimerW);
  URN_REG_K32_BOTH(rt, "CreateWaitableTimerExW", k32_CreateWaitableTimerExW);
  URN_REG_K32(rt, "SetWaitableTimer",         k32_SetWaitableTimer);
  URN_REG_K32_BOTH(rt, "CancelWaitableTimer", k32_CancelWaitableTimer);
  URN_REG_K32(rt, "SetEvent",                 k32_SetEvent);
  URN_REG_K32(rt, "ResetEvent",               k32_ResetEvent);
  URN_REG_K32_BOTH(rt, "PulseEvent",          k32_PulseEvent);
  URN_REG_K32(rt, "WaitForSingleObject",      k32_WaitForSingleObject);
  URN_REG_K32(rt, "WaitForSingleObjectEx",    k32_WaitForSingleObjectEx);
  URN_REG_K32(rt, "WaitForMultipleObjects",   k32_WaitForMultipleObjects);
  URN_REG_K32(rt, "WaitForMultipleObjectsEx", k32_WaitForMultipleObjectsEx);
  URN_REG_K32(rt, "CreateThread",             k32_CreateThread);
  URN_REG_K32(rt, "ResumeThread",             k32_ResumeThread);
  URN_REG_K32(rt, "SuspendThread",            k32_SuspendThread);
  URN_REG_K32(rt, "GetThreadId",              k32_GetThreadId);
  URN_REG_K32_BOTH(rt, "SetThreadDescription",k32_SetThreadDescription);
  URN_REG_K32_BOTH(rt, "GetThreadDescription",   k32_GetThreadDescription);
  URN_REG_K32(rt, "DuplicateHandle",          k32_DuplicateHandle);
  URN_REG_K32(rt, "GetExitCodeThread",        k32_GetExitCodeThread);
  URN_REG_K32(rt, "Sleep",                    k32_Sleep);
  URN_REG_K32(rt, "SleepEx",                  k32_SleepEx);
  URN_REG_K32(rt, "SwitchToThread",           k32_SwitchToThread);
}

} // namespace urn::win32

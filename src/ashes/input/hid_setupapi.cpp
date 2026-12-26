#include "ashes/input/input_sdl.hpp"
#include "runtime/runtime.hpp"
#include "runtime/win32_types.hpp"
#include "cpu/win64_ctx.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>
#include <linux/hidraw.h>
#include <sys/ioctl.h>

namespace urn::win32 {

namespace {

URN_MS_ABI void hid_GetHidGuid(void* guid_out) {
  if (!guid_out) return;
  // Standard Windows GUID_DEVINTERFACE_HID {4D1E55B2-F16F-11CF-88CB-001111000030}
  static constexpr uint8_t kHidGuid[16] = {
      0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11,
      0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
  std::memcpy(guid_out, kHidGuid, 16);
}
URN_MS_ABI HANDLE sp_SetupDiGetClassDevsW(const void*, LPCWSTR, HANDLE, DWORD) {
  return kInvalidHandle;
}
URN_MS_ABI BOOL sp_SetupDiEnumDeviceInterfaces(HANDLE, void*, const void*, DWORD, void*) {
  return 0;
}
URN_MS_ABI BOOL sp_SetupDiDestroyDeviceInfoList(HANDLE) {
  return 1;
}
URN_MS_ABI BOOL sp_SetupDiEnumDeviceInfo(HANDLE, DWORD, void*) {
  cpu::set_last_error(259 /*ERROR_NO_MORE_ITEMS*/);
  return 0;
}
URN_MS_ABI BOOL sp_SetupDiGetDeviceInterfaceDetailW(HANDLE, void*, void*, DWORD, DWORD* req, void*) {
  if (req) *req = 0;
  cpu::set_last_error(259);
  return 0;
}
URN_MS_ABI BOOL sp_SetupDiGetDeviceInstanceIdW(HANDLE, void*, LPWSTR, DWORD, DWORD* req) {
  if (req) *req = 0;
  cpu::set_last_error(259);
  return 0;
}

struct HIDD_ATTRIBUTES_W {
  ULONG    Size;
  uint16_t VendorID;
  uint16_t ProductID;
  uint16_t VersionNumber;
};

struct HIDP_CAPS_W {
  uint16_t Usage, UsagePage;
  uint16_t InputReportByteLength, OutputReportByteLength, FeatureReportByteLength;
  uint16_t Reserved[17];
  uint16_t NumberLinkCollectionNodes;
  uint16_t NumberInputButtonCaps, NumberInputValueCaps, NumberInputDataIndices;
  uint16_t NumberOutputButtonCaps, NumberOutputValueCaps, NumberOutputDataIndices;
  uint16_t NumberFeatureButtonCaps, NumberFeatureValueCaps, NumberFeatureDataIndices;
};

URN_MS_ABI BOOL hid_GetAttributes(HANDLE h, HIDD_ATTRIBUTES_W* attr) {
  if (!attr) return 0;
  int fd = get_host_fd(h);
  if (fd < 0) return 0;
  struct hidraw_devinfo info{};
  if (::ioctl(fd, HIDIOCGRAWINFO, &info) != 0) return 0;
  attr->Size = sizeof(HIDD_ATTRIBUTES_W);
  attr->VendorID = static_cast<uint16_t>(info.vendor);
  attr->ProductID = static_cast<uint16_t>(info.product);
  attr->VersionNumber = 0x0100;
  return 1;
}

URN_MS_ABI BOOL hid_GetRawString(HANDLE h, void* buf, ULONG bytes) {
  if (!buf || bytes < 2) return 0;
  int fd = get_host_fd(h);
  if (fd < 0) return 0;
  char name[256]{};
  if (::ioctl(fd, HIDIOCGRAWNAME(sizeof(name)), name) < 0) return 0;
  std::u16string w = utf::utf8_to_utf16(name);
  size_t maxc = (bytes / 2) - 1;
  size_t c = std::min<size_t>(w.size(), maxc);
  std::memcpy(buf, w.data(), c * 2);
  static_cast<char16_t*>(buf)[c] = 0;
  return 1;
}

URN_MS_ABI BOOL hid_GetPreparsedData(HANDLE, void** ppd) {
  if (!ppd) return 0;
  auto* caps = new HIDP_CAPS_W{};
  caps->UsagePage = 0x01; caps->Usage = 0x05; // Generic Desktop / Gamepad
  caps->InputReportByteLength = 64;
  caps->OutputReportByteLength = 64;
  *ppd = caps;
  return 1;
}

URN_MS_ABI BOOL hid_FreePreparsedData(void* ppd) {
  delete static_cast<HIDP_CAPS_W*>(ppd);
  return 1;
}

URN_MS_ABI int32_t hidp_GetCaps(void* ppd, HIDP_CAPS_W* out) {
  if (!ppd || !out) return static_cast<int32_t>(0xC0110001u);
  *out = *static_cast<HIDP_CAPS_W*>(ppd);
  return 0x00110000; // HIDP_STATUS_SUCCESS
}

URN_MS_ABI int32_t hidp_GetButtonCaps(int, void*, uint16_t* len, void*) {
  if (len) *len = 0;
  return 0x00110000;
}
URN_MS_ABI int32_t hidp_GetValueCaps(int, void*, uint16_t* len, void*) {
  if (len) *len = 0;
  return 0x00110000;
}
URN_MS_ABI ULONG hidp_MaxDataListLength(int, void*) { return 0; }
URN_MS_ABI int32_t hidp_GetData(int, void*, ULONG* len, void*, char*, ULONG) {
  if (len) *len = 0;
  return 0x00110000;
}
URN_MS_ABI int32_t hidp_SetUsages(int, uint16_t, uint16_t, uint16_t*, ULONG*, void*, char*, ULONG) {
  return 0x00110000;
}
URN_MS_ABI int32_t hidp_SetUsageValue(int, uint16_t, uint16_t, uint16_t, ULONG, void*, char*, ULONG) {
  return 0x00110000;
}

} // namespace

void register_hid_setupapi(Runtime& rt) {
  rt.register_api("setupapi.dll", "SetupDiGetClassDevsW",             &sp_SetupDiGetClassDevsW);
  rt.register_api("setupapi.dll", "SetupDiGetClassDevsA",             &sp_SetupDiGetClassDevsW);
  rt.register_api("setupapi.dll", "SetupDiEnumDeviceInterfaces",      &sp_SetupDiEnumDeviceInterfaces);
  rt.register_api("setupapi.dll", "SetupDiDestroyDeviceInfoList",     &sp_SetupDiDestroyDeviceInfoList);
  rt.register_api("setupapi.dll", "SetupDiEnumDeviceInfo",            &sp_SetupDiEnumDeviceInfo);
  rt.register_api("setupapi.dll", "SetupDiGetDeviceInterfaceDetailW", &sp_SetupDiGetDeviceInterfaceDetailW);
  rt.register_api("setupapi.dll", "SetupDiGetDeviceInterfaceDetailA", &sp_SetupDiGetDeviceInterfaceDetailW);
  rt.register_api("setupapi.dll", "SetupDiGetDeviceInstanceIdW",      &sp_SetupDiGetDeviceInstanceIdW);
  rt.register_api("hid.dll",      "HidD_GetHidGuid",                  &hid_GetHidGuid);
  rt.register_api("hid.dll",      "HidD_GetAttributes",               &hid_GetAttributes);
  rt.register_api("hid.dll",      "HidD_GetManufacturerString",       &hid_GetRawString);
  rt.register_api("hid.dll",      "HidD_GetProductString",            &hid_GetRawString);
  rt.register_api("hid.dll",      "HidD_GetSerialNumberString",       &hid_GetRawString);
  rt.register_api("hid.dll",      "HidD_GetPreparsedData",            &hid_GetPreparsedData);
  rt.register_api("hid.dll",      "HidD_FreePreparsedData",           &hid_FreePreparsedData);
  rt.register_api("hid.dll",      "HidP_GetCaps",                     &hidp_GetCaps);
  rt.register_api("hid.dll",      "HidP_GetButtonCaps",               &hidp_GetButtonCaps);
  rt.register_api("hid.dll",      "HidP_GetValueCaps",                &hidp_GetValueCaps);
  rt.register_api("hid.dll",      "HidP_MaxDataListLength",           &hidp_MaxDataListLength);
  rt.register_api("hid.dll",      "HidP_GetData",                     &hidp_GetData);
  rt.register_api("hid.dll",      "HidP_SetUsages",                   &hidp_SetUsages);
  rt.register_api("hid.dll",      "HidP_SetUsageValue",               &hidp_SetUsageValue);
}

} // namespace urn::win32

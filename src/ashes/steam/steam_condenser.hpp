#pragma once

#include "runtime/runtime.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace urn::win32 {

// Configure Steam Condenser before Runtime::init() / load_module().
void set_steam_condenser_enabled(bool enabled);
bool steam_condenser_enabled();
void set_steam_condenser_language(std::string_view lang);
void set_steam_condenser_appid(uint32_t appid);

// Internal interface factory & callback queue shared between steam_condenser.cpp,
// steam_interfaces.cpp, and wow32_steam.cpp.
namespace steam_detail {

struct QueuedCallback {
  int32_t callback_id;
  std::vector<uint8_t> payload;
};

void init_condenser_core();
uint32_t get_app_id();
uint64_t get_steam_id();
const std::string& get_language();
std::string get_cloud_dir_host();
std::string get_stats_file_host();

void queue_callback(int32_t callback_id, const void* data, size_t size);
std::vector<QueuedCallback> drain_queued_callbacks();
void clear_queued_callbacks();
void* find_or_create_interface(std::string_view version);
void* get_steam_client_interface();
void  register_steam_flat_apis(Runtime& rt, const char* dll);

} // namespace steam_detail

void register_steam_condenser(Runtime& rt);
void register_wow32_steam();

} // namespace urn::win32

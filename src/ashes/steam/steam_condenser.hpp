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

// Shared host-native Steam Condenser core (used by both 64-bit steam_api64.dll and 32-bit steam_api.dll)
uint32_t seconds_since_app_active();
uint32_t server_real_time();

bool stats_request_current();
bool stats_get_int(const char* name, int32_t* out);
bool stats_get_float(const char* name, float* out);
bool stats_set_int(const char* name, int32_t val);
bool stats_set_float(const char* name, float val);
bool stats_get_achievement(const char* name, uint8_t* out);
bool stats_set_achievement(const char* name);
bool stats_clear_achievement(const char* name);
bool stats_store();
bool stats_reset_all(bool achievements_too);

bool        cloud_write(const char* file, const void* data, int32_t len);
int32_t     cloud_read(const char* file, void* data, int32_t max_len);
bool        cloud_delete(const char* file);
bool        cloud_exists(const char* file);
int32_t     cloud_file_size(const char* file);
int32_t     cloud_file_count();
std::string cloud_file_name_and_size(int32_t index, int32_t* out_size);

} // namespace steam_detail

void register_steam_condenser(Runtime& rt);
void register_wow32_steam();

} // namespace urn::win32

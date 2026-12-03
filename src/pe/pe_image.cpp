#include "pe/pe_image.hpp"
#include "common/utf.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <span>

namespace urn::pe {

namespace {

template <typename T>
bool read_pod(std::span<const uint8_t> buf, size_t offset, T& out) {
  if (offset > buf.size() || buf.size() - offset < sizeof(T)) {
    return false;
  }
  std::memcpy(&out, buf.data() + offset, sizeof(T));
  return true;
}

std::optional<size_t> rva_to_offset(const std::vector<SectionInfo>& secs,
                                    uint32_t rva,
                                    size_t file_size) {
  for (const auto& s : secs) {
    uint32_t span = std::max(s.virtual_size, s.raw_size);
    if (rva >= s.virtual_address && rva < s.virtual_address + span) {
      uint32_t delta = rva - s.virtual_address;
      if (delta < s.raw_size) {
        size_t off = static_cast<size_t>(s.raw_offset) + delta;
        if (off < file_size) {
          return off;
        }
      }
      return std::nullopt;
    }
  }
  if (rva < file_size) {
    return static_cast<size_t>(rva);
  }
  return std::nullopt;
}

std::string read_cstr(std::span<const uint8_t> buf, size_t offset, size_t max_len = 512) {
  std::string out;
  for (size_t i = 0; i < max_len && offset + i < buf.size(); ++i) {
    char c = static_cast<char>(buf[offset + i]);
    if (c == '\0') break;
    out.push_back(c);
  }
  return out;
}

bool read_file_bytes(const std::filesystem::path& p, std::vector<uint8_t>& out) {
  std::ifstream f(p, std::ios::binary | std::ios::ate);
  if (!f) return false;
  auto sz = f.tellg();
  if (sz <= 0) return false;
  out.resize(static_cast<size_t>(sz));
  f.seekg(0, std::ios::beg);
  return static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), sz));
}

struct DataDir {
  uint32_t rva = 0;
  uint32_t size = 0;
};

} // namespace

std::optional<PeMetadata> parse_metadata(const std::filesystem::path& file_path,
                                         std::string* err_out) {
  std::vector<uint8_t> data;
  if (!read_file_bytes(file_path, data)) {
    if (err_out) *err_out = "failed to open file";
    return std::nullopt;
  }
  std::span<const uint8_t> buf(data);

  uint16_t mz = 0;
  uint32_t pe_off = 0;
  if (!read_pod(buf, 0, mz) || mz != 0x5A4D || !read_pod(buf, 0x3C, pe_off)) {
    if (err_out) *err_out = "not an MZ executable";
    return std::nullopt;
  }

  uint32_t pe_sig = 0;
  if (!read_pod(buf, pe_off, pe_sig) || pe_sig != 0x00004550) {
    if (err_out) *err_out = "missing PE\\0\\0 signature";
    return std::nullopt;
  }

  uint16_t machine = 0;
  uint16_t num_sections = 0;
  uint16_t opt_hdr_size = 0;
  uint16_t characteristics = 0;
  if (!read_pod(buf, pe_off + 4, machine) ||
      !read_pod(buf, pe_off + 6, num_sections) ||
      !read_pod(buf, pe_off + 20, opt_hdr_size) ||
      !read_pod(buf, pe_off + 22, characteristics)) {
    if (err_out) *err_out = "truncated COFF header";
    return std::nullopt;
  }

  PeMetadata meta;
  meta.path = file_path;
  meta.is_dll = (characteristics & 0x2000) != 0;

  switch (machine) {
    case 0x014C: meta.arch = Arch::X86; break;
    case 0x8664: meta.arch = Arch::X86_64; break;
    case 0xAA64: meta.arch = Arch::ARM64; break;
    default:     meta.arch = Arch::Unknown; break;
  }

  size_t opt_off = pe_off + 24;
  uint16_t opt_magic = 0;
  if (!read_pod(buf, opt_off, opt_magic)) {
    if (err_out) *err_out = "missing optional header";
    return std::nullopt;
  }

  if (opt_magic == 0x020B) {
    meta.is_64bit = true;
  } else if (opt_magic == 0x010B) {
    meta.is_64bit = false;
  } else {
    if (err_out) *err_out = "unsupported PE optional header magic";
    return std::nullopt;
  }

  read_pod(buf, opt_off + 16, meta.entry_point_rva);
  if (meta.is_64bit) {
    read_pod(buf, opt_off + 24, meta.image_base);
  } else {
    uint32_t ib32 = 0;
    read_pod(buf, opt_off + 28, ib32);
    meta.image_base = ib32;
  }
  read_pod(buf, opt_off + 56, meta.size_of_image);
  read_pod(buf, opt_off + 68, meta.subsystem);

  uint32_t num_rva_and_sizes = 0;
  size_t dd_off = opt_off + (meta.is_64bit ? 112 : 96);
  read_pod(buf, dd_off - 4, num_rva_and_sizes);

  DataDir dirs[16]{};
  uint32_t max_dirs = std::min<uint32_t>(num_rva_and_sizes, 16);
  for (uint32_t i = 0; i < max_dirs; ++i) {
    read_pod(buf, dd_off + i * 8, dirs[i].rva);
    read_pod(buf, dd_off + i * 8 + 4, dirs[i].size);
  }

  meta.has_exceptions = (dirs[3].rva != 0 && dirs[3].size != 0);
  meta.has_tls        = (dirs[9].rva != 0 && dirs[9].size != 0);
  meta.is_clr_managed = (dirs[14].rva != 0 && dirs[14].size != 0);

  size_t sec_off = opt_off + opt_hdr_size;
  meta.sections.reserve(num_sections);
  for (uint16_t i = 0; i < num_sections; ++i) {
    size_t s = sec_off + static_cast<size_t>(i) * 40;
    if (s + 40 > buf.size()) break;
    SectionInfo info;
    char raw_name[9]{};
    std::memcpy(raw_name, buf.data() + s, 8);
    info.name = raw_name;
    read_pod(buf, s + 8, info.virtual_size);
    read_pod(buf, s + 12, info.virtual_address);
    read_pod(buf, s + 16, info.raw_size);
    read_pod(buf, s + 20, info.raw_offset);
    read_pod(buf, s + 36, info.characteristics);
    meta.sections.push_back(std::move(info));
  }

  // Parse Import Directory (index 1)
  if (dirs[1].rva != 0) {
    auto imp_off_opt = rva_to_offset(meta.sections, dirs[1].rva, buf.size());
    if (imp_off_opt) {
      size_t desc_off = *imp_off_opt;
      while (desc_off + 20 <= buf.size()) {
        uint32_t orig_first_thunk = 0;
        uint32_t name_rva = 0;
        uint32_t first_thunk = 0;
        read_pod(buf, desc_off + 0, orig_first_thunk);
        read_pod(buf, desc_off + 12, name_rva);
        read_pod(buf, desc_off + 16, first_thunk);
        if (orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0) {
          break;
        }
        desc_off += 20;

        auto name_off = rva_to_offset(meta.sections, name_rva, buf.size());
        if (!name_off) continue;

        ImportModule mod;
        mod.dll_name = read_cstr(buf, *name_off);
        mod.dll_name_lower = utf::ascii_lower(mod.dll_name);

        uint32_t thunk_rva = orig_first_thunk ? orig_first_thunk : first_thunk;
        auto thunk_off_opt = rva_to_offset(meta.sections, thunk_rva, buf.size());
        if (thunk_off_opt) {
          size_t toff = *thunk_off_opt;
          uint32_t idx = 0;
          while (true) {
            ImportSymbol sym;
            sym.iat_rva = first_thunk + idx * (meta.is_64bit ? 8u : 4u);
            if (meta.is_64bit) {
              uint64_t val = 0;
              if (!read_pod(buf, toff, val) || val == 0) break;
              toff += 8;
              if (val & (1ULL << 63)) {
                sym.by_ordinal = true;
                sym.ordinal = static_cast<uint16_t>(val & 0xFFFF);
              } else {
                auto hint_off = rva_to_offset(meta.sections, static_cast<uint32_t>(val & 0x7FFFFFFF), buf.size());
                if (hint_off && *hint_off + 2 < buf.size()) {
                  read_pod(buf, *hint_off, sym.ordinal);
                  sym.name = read_cstr(buf, *hint_off + 2);
                }
              }
            } else {
              uint32_t val = 0;
              if (!read_pod(buf, toff, val) || val == 0) break;
              toff += 4;
              if (val & (1U << 31)) {
                sym.by_ordinal = true;
                sym.ordinal = static_cast<uint16_t>(val & 0xFFFF);
              } else {
                auto hint_off = rva_to_offset(meta.sections, val & 0x7FFFFFFF, buf.size());
                if (hint_off && *hint_off + 2 < buf.size()) {
                  read_pod(buf, *hint_off, sym.ordinal);
                  sym.name = read_cstr(buf, *hint_off + 2);
                }
              }
            }
            mod.symbols.push_back(std::move(sym));
            ++idx;
          }
        }
        meta.imports.push_back(std::move(mod));
      }
    }
  }

  // Parse Delay-Load Import Directory (index 13)
  if (dirs[13].rva != 0 && dirs[13].size >= 32) {
    auto dly_off_opt = rva_to_offset(meta.sections, dirs[13].rva, buf.size());
    if (dly_off_opt) {
      size_t off = *dly_off_opt;
      while (off + 32 <= buf.size()) {
        uint32_t gr_attrs = 0, name_rva = 0, iat_rva = 0, int_rva = 0;
        read_pod(buf, off + 0,  gr_attrs);
        read_pod(buf, off + 4,  name_rva);
        read_pod(buf, off + 12, iat_rva);
        read_pod(buf, off + 16, int_rva);
        off += 32;
        if (name_rva == 0 && int_rva == 0) break;
        // gr_attrs bit 0 == 1 means RVAs (standard on PE32+); 0 means VAs (subtract image_base)
        auto to_rva = [&](uint32_t v) -> uint32_t {
          return (gr_attrs & 1u) ? v : static_cast<uint32_t>(v - static_cast<uint32_t>(meta.image_base));
        };
        auto name_off = rva_to_offset(meta.sections, to_rva(name_rva), buf.size());
        if (!name_off) continue;

        ImportModule mod;
        mod.dll_name = read_cstr(buf, *name_off);
        mod.dll_name_lower = utf::ascii_lower(mod.dll_name);
        auto thunk_off_opt = rva_to_offset(meta.sections, to_rva(int_rva), buf.size());
        if (thunk_off_opt) {
          size_t toff = *thunk_off_opt;
          uint32_t idx = 0;
          while (true) {
            ImportSymbol sym;
            sym.iat_rva = to_rva(iat_rva) + idx * (meta.is_64bit ? 8u : 4u);
            if (meta.is_64bit) {
              uint64_t val = 0;
              if (!read_pod(buf, toff, val) || val == 0) break;
              toff += 8;
              if (val & (1ULL << 63)) {
                sym.by_ordinal = true;
                sym.ordinal = static_cast<uint16_t>(val & 0xFFFF);
              } else {
                auto hint_off = rva_to_offset(meta.sections, to_rva(static_cast<uint32_t>(val & 0x7FFFFFFF)), buf.size());
                if (hint_off && *hint_off + 2 < buf.size()) {
                  read_pod(buf, *hint_off, sym.ordinal);
                  sym.name = read_cstr(buf, *hint_off + 2);
                }
              }
            } else {
              uint32_t val = 0;
              if (!read_pod(buf, toff, val) || val == 0) break;
              toff += 4;
              if (val & (1U << 31)) {
                sym.by_ordinal = true;
                sym.ordinal = static_cast<uint16_t>(val & 0xFFFF);
              } else {
                auto hint_off = rva_to_offset(meta.sections, to_rva(val & 0x7FFFFFFF), buf.size());
                if (hint_off && *hint_off + 2 < buf.size()) {
                  read_pod(buf, *hint_off, sym.ordinal);
                  sym.name = read_cstr(buf, *hint_off + 2);
                }
              }
            }
            mod.symbols.push_back(std::move(sym));
            ++idx;
          }
        }
        meta.delay_imports.push_back(std::move(mod));
      }
    }
  }

  // Parse Export Directory (index 0)
  if (dirs[0].rva != 0 && dirs[0].size >= 40) {
    auto exp_off_opt = rva_to_offset(meta.sections, dirs[0].rva, buf.size());
    if (exp_off_opt && *exp_off_opt + 40 <= buf.size()) {
      size_t eoff = *exp_off_opt;
      uint32_t ordinal_base = 0;
      uint32_t num_funcs = 0;
      uint32_t num_names = 0;
      uint32_t addr_funcs_rva = 0;
      uint32_t addr_names_rva = 0;
      uint32_t addr_ords_rva = 0;
      read_pod(buf, eoff + 16, ordinal_base);
      read_pod(buf, eoff + 20, num_funcs);
      read_pod(buf, eoff + 24, num_names);
      read_pod(buf, eoff + 28, addr_funcs_rva);
      read_pod(buf, eoff + 32, addr_names_rva);
      read_pod(buf, eoff + 36, addr_ords_rva);

      auto funcs_off = rva_to_offset(meta.sections, addr_funcs_rva, buf.size());
      auto names_off = rva_to_offset(meta.sections, addr_names_rva, buf.size());
      auto ords_off  = rva_to_offset(meta.sections, addr_ords_rva, buf.size());

      if (funcs_off && num_funcs < 200000) {
        std::vector<std::string> func_names(num_funcs);
        if (names_off && ords_off) {
          for (uint32_t i = 0; i < num_names; ++i) {
            uint32_t nrva = 0;
            uint16_t ord_idx = 0;
            if (!read_pod(buf, *names_off + i * 4, nrva) ||
                !read_pod(buf, *ords_off + i * 2, ord_idx)) {
              break;
            }
            if (ord_idx < num_funcs) {
              if (auto noff = rva_to_offset(meta.sections, nrva, buf.size())) {
                func_names[ord_idx] = read_cstr(buf, *noff);
              }
            }
          }
        }
        for (uint32_t i = 0; i < num_funcs; ++i) {
          uint32_t fn_rva = 0;
          if (!read_pod(buf, *funcs_off + i * 4, fn_rva) || fn_rva == 0) {
            continue;
          }
          ExportSymbol es;
          es.ordinal = static_cast<uint16_t>(ordinal_base + i);
          es.rva = fn_rva;
          es.name = std::move(func_names[i]);
          if (fn_rva >= dirs[0].rva && fn_rva < dirs[0].rva + dirs[0].size) {
            if (auto foff = rva_to_offset(meta.sections, fn_rva, buf.size())) {
              es.forwarder = read_cstr(buf, *foff);
            }
          }
          meta.exports.push_back(std::move(es));
        }
      }
    }
  }

  return meta;
}

std::optional<IconPayload> extract_best_icon(const std::filesystem::path& file_path) {
  std::vector<uint8_t> data;
  if (!read_file_bytes(file_path, data)) return std::nullopt;
  std::span<const uint8_t> buf(data);

  uint16_t mz = 0;
  uint32_t pe_off = 0;
  if (!read_pod(buf, 0, mz) || mz != 0x5A4D || !read_pod(buf, 0x3C, pe_off)) return std::nullopt;
  uint16_t num_sections = 0, opt_size = 0, opt_magic = 0;
  if (!read_pod(buf, pe_off + 6, num_sections) ||
      !read_pod(buf, pe_off + 20, opt_size) ||
      !read_pod(buf, pe_off + 24, opt_magic)) {
    return std::nullopt;
  }
  bool is64 = (opt_magic == 0x020B);
  size_t dd_off = pe_off + 24 + (is64 ? 112 : 96);
  uint32_t rsrc_rva = 0, rsrc_size = 0;
  if (!read_pod(buf, dd_off + 2 * 8, rsrc_rva) ||
      !read_pod(buf, dd_off + 2 * 8 + 4, rsrc_size) || rsrc_rva == 0) {
    return std::nullopt;
  }

  std::vector<SectionInfo> secs;
  size_t sec_off = pe_off + 24 + opt_size;
  for (uint16_t i = 0; i < num_sections; ++i) {
    size_t s = sec_off + static_cast<size_t>(i) * 40;
    SectionInfo si;
    read_pod(buf, s + 8, si.virtual_size);
    read_pod(buf, s + 12, si.virtual_address);
    read_pod(buf, s + 16, si.raw_size);
    read_pod(buf, s + 20, si.raw_offset);
    secs.push_back(si);
  }

  auto rsrc_base_opt = rva_to_offset(secs, rsrc_rva, buf.size());
  if (!rsrc_base_opt) return std::nullopt;
  size_t rsrc_base = *rsrc_base_opt;

  struct RawResource {
    uint32_t id = 0;
    uint32_t data_rva = 0;
    uint32_t size = 0;
  };

  auto enum_type_leaves = [&](uint16_t target_type) -> std::vector<RawResource> {
    std::vector<RawResource> out;
    uint16_t named_cnt = 0, id_cnt = 0;
    if (!read_pod(buf, rsrc_base + 12, named_cnt) || !read_pod(buf, rsrc_base + 14, id_cnt)) {
      return out;
    }
    uint32_t total0 = static_cast<uint32_t>(named_cnt) + id_cnt;
    for (uint32_t i = 0; i < total0; ++i) {
      uint32_t name_or_id = 0, offset_to_dir = 0;
      if (!read_pod(buf, rsrc_base + 16 + i * 8, name_or_id) ||
          !read_pod(buf, rsrc_base + 16 + i * 8 + 4, offset_to_dir)) {
        break;
      }
      if ((name_or_id & 0x80000000u) != 0 || (name_or_id & 0xFFFFu) != target_type) continue;
      if ((offset_to_dir & 0x80000000u) == 0) continue;

      size_t dir1 = rsrc_base + (offset_to_dir & 0x7FFFFFFFu);
      uint16_t n1 = 0, id1 = 0;
      if (!read_pod(buf, dir1 + 12, n1) || !read_pod(buf, dir1 + 14, id1)) continue;
      uint32_t total1 = static_cast<uint32_t>(n1) + id1;
      for (uint32_t j = 0; j < total1; ++j) {
        uint32_t res_id = 0, off2 = 0;
        if (!read_pod(buf, dir1 + 16 + j * 8, res_id) ||
            !read_pod(buf, dir1 + 16 + j * 8 + 4, off2)) {
          break;
        }
        if ((off2 & 0x80000000u) == 0) continue;
        size_t dir2 = rsrc_base + (off2 & 0x7FFFFFFFu);
        uint16_t n2 = 0, id2 = 0;
        if (!read_pod(buf, dir2 + 12, n2) || !read_pod(buf, dir2 + 14, id2)) continue;
        if (static_cast<uint32_t>(n2) + id2 == 0) continue;
        uint32_t leaf_off = 0;
        if (!read_pod(buf, dir2 + 16 + 4, leaf_off) || (leaf_off & 0x80000000u) != 0) continue;
        size_t data_entry = rsrc_base + leaf_off;
        RawResource rr;
        rr.id = res_id & 0x7FFFFFFFu;
        if (read_pod(buf, data_entry + 0, rr.data_rva) &&
            read_pod(buf, data_entry + 4, rr.size)) {
          out.push_back(rr);
        }
      }
    }
    return out;
  };

  // RT_GROUP_ICON = 14, RT_ICON = 3
  auto groups = enum_type_leaves(14);
  auto icons  = enum_type_leaves(3);
  if (icons.empty()) return std::nullopt;

  uint16_t best_icon_id = 0;
  uint32_t best_score = 0;
  uint32_t best_w = 0, best_h = 0;
  uint16_t best_bpp = 0;

  if (!groups.empty()) {
    if (auto goff = rva_to_offset(secs, groups[0].data_rva, buf.size())) {
      uint16_t count = 0;
      if (read_pod(buf, *goff + 4, count)) {
        for (uint16_t i = 0; i < count; ++i) {
          size_t e = *goff + 6 + static_cast<size_t>(i) * 14;
          if (e + 14 > buf.size()) break;
          uint8_t w8 = buf[e + 0];
          uint8_t h8 = buf[e + 1];
          uint16_t bpp = 0, icon_id = 0;
          uint32_t bytes_in_res = 0;
          read_pod(buf, e + 6, bpp);
          read_pod(buf, e + 8, bytes_in_res);
          read_pod(buf, e + 12, icon_id);
          uint32_t w = (w8 == 0) ? 256u : w8;
          uint32_t h = (h8 == 0) ? 256u : h8;
          uint32_t score = w * h * std::max<uint16_t>(bpp, 8) + (bytes_in_res >> 8);
          if (score > best_score) {
            best_score = score;
            best_icon_id = icon_id;
            best_w = w;
            best_h = h;
            best_bpp = bpp;
          }
        }
      }
    }
  }

  const RawResource* chosen = nullptr;
  for (const auto& ic : icons) {
    if (ic.id == best_icon_id) {
      chosen = &ic;
      break;
    }
  }
  if (!chosen) {
    chosen = &*std::max_element(icons.begin(), icons.end(),
                                [](const RawResource& a, const RawResource& b) {
                                  return a.size < b.size;
                                });
  }

  auto ioff = rva_to_offset(secs, chosen->data_rva, buf.size());
  if (!ioff || *ioff + chosen->size > buf.size() || chosen->size < 8) {
    return std::nullopt;
  }

  IconPayload payload;
  payload.width = best_w;
  payload.height = best_h;
  payload.bit_count = best_bpp;

  const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (std::memcmp(buf.data() + *ioff, png_sig, 8) == 0) {
    payload.is_png = true;
    payload.bytes.assign(buf.data() + *ioff, buf.data() + *ioff + chosen->size);
  } else {
    // Wrap raw DIB slice in a single-entry .ico header so standard image decoders/UI can load it directly.
    payload.is_png = false;
    payload.bytes.resize(22 + chosen->size);
    uint8_t hdr[22]{};
    hdr[2] = 1; // ICO type
    hdr[4] = 1; // 1 image
    hdr[6] = (best_w >= 256) ? 0 : static_cast<uint8_t>(best_w);
    hdr[7] = (best_h >= 256) ? 0 : static_cast<uint8_t>(best_h);
    std::memcpy(hdr + 12, &best_bpp, 2);
    std::memcpy(hdr + 14, &chosen->size, 4);
    uint32_t img_offset = 22;
    std::memcpy(hdr + 18, &img_offset, 4);
    std::memcpy(payload.bytes.data(), hdr, 22);
    std::memcpy(payload.bytes.data() + 22, buf.data() + *ioff, chosen->size);
  }
  return payload;
}

} // namespace urn::pe

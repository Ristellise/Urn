#include "ashes/vfs/font_alias.hpp"
#include "common/log.hpp"

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace urn::vfs {

namespace {

uint16_t rd_be16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t rd_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8)  |
         static_cast<uint32_t>(p[3]);
}

void wr_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v & 0xFF);
}

void wr_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[3] = static_cast<uint8_t>(v & 0xFF);
}

uint32_t sfnt_checksum(const uint8_t* data, size_t len) {
  uint32_t sum = 0;
  size_t nlongs = (len + 3) / 4;
  for (size_t i = 0; i < nlongs; ++i) {
    uint8_t b[4]{0, 0, 0, 0};
    for (size_t k = 0; k < 4 && (i * 4 + k) < len; ++k) {
      b[k] = data[i * 4 + k];
    }
    sum += rd_be32(b);
  }
  return sum;
}

} // namespace

bool write_aliased_ttf(const std::filesystem::path& src_ttf,
                       const std::filesystem::path& dst_ttf,
                       std::string_view alias_family) {
  std::ifstream in(src_ttf, std::ios::binary | std::ios::ate);
  if (!in) return false;
  size_t sz = static_cast<size_t>(in.tellg());
  if (sz < 64) return false;
  std::vector<uint8_t> buf(sz);
  in.seekg(0, std::ios::beg);
  if (!in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz))) return false;

  // Verify single-font TrueType/OpenType SFNT header (0x00010000 or 'OTTO')
  uint32_t sfnt_ver = rd_be32(buf.data());
  if (sfnt_ver != 0x00010000u && sfnt_ver != 0x4F54544Fu) {
    return false;
  }

  uint16_t num_tables = rd_be16(buf.data() + 4);
  if (12u + static_cast<size_t>(num_tables) * 16u > buf.size()) return false;

  size_t name_rec_off = 0;
  uint32_t name_off = 0, name_len = 0;
  for (uint16_t i = 0; i < num_tables; ++i) {
    size_t rec = 12u + static_cast<size_t>(i) * 16u;
    if (std::memcmp(buf.data() + rec, "name", 4) == 0) {
      name_rec_off = rec;
      name_off = rd_be32(buf.data() + rec + 8);
      name_len = rd_be32(buf.data() + rec + 12);
      break;
    }
  }
  if (name_rec_off == 0 || name_off + name_len > buf.size() || name_len < 12) return false;

  // Build a clean replacement `name` table containing standard Windows (Platform 3, Enc 1, Lang 0x0409)
  // AND Mac (Platform 1, Enc 0, Lang 0) records for Family(1), Subfamily(2), Unique(3), Full(4), PostScript(6), TypoFamily(16).
  std::string fam(alias_family);
  std::string ps_name;
  for (char c : fam) {
    if (c != ' ') ps_name.push_back(c);
  }
  const std::pair<uint16_t, std::string> entries[] = {
    {1, fam},
    {2, "Regular"},
    {3, fam + " Regular"},
    {4, fam},
    {6, ps_name},
    {16, fam},
  };

  struct BuiltRec {
    uint16_t plat, enc, lang, nid;
    std::vector<uint8_t> bytes;
  };
  std::vector<BuiltRec> recs;
  for (const auto& [nid, text] : entries) {
    // Mac Roman (Platform 1, Enc 0, Lang 0)
    recs.push_back(BuiltRec{1, 0, 0, nid, std::vector<uint8_t>(text.begin(), text.end())});
  }
  for (const auto& [nid, text] : entries) {
    // Windows UTF-16BE (Platform 3, Enc 1, Lang 0x0409)
    std::vector<uint8_t> u16be;
    u16be.reserve(text.size() * 2);
    for (unsigned char c : text) {
      u16be.push_back(0);
      u16be.push_back(c);
    }
    recs.push_back(BuiltRec{3, 1, 0x0409, nid, std::move(u16be)});
  }

  size_t header_sz = 6u + recs.size() * 12u;
  std::vector<uint8_t> new_name(header_sz, 0);
  wr_be16(new_name.data() + 0, 0); // format 0
  wr_be16(new_name.data() + 2, static_cast<uint16_t>(recs.size()));
  wr_be16(new_name.data() + 4, static_cast<uint16_t>(header_sz));

  std::vector<uint8_t> str_blob;
  for (size_t i = 0; i < recs.size(); ++i) {
    const auto& r = recs[i];
    size_t roff = 6u + i * 12u;
    wr_be16(new_name.data() + roff + 0, r.plat);
    wr_be16(new_name.data() + roff + 2, r.enc);
    wr_be16(new_name.data() + roff + 4, r.lang);
    wr_be16(new_name.data() + roff + 6, r.nid);
    wr_be16(new_name.data() + roff + 8, static_cast<uint16_t>(r.bytes.size()));
    wr_be16(new_name.data() + roff + 10, static_cast<uint16_t>(str_blob.size()));
    str_blob.insert(str_blob.end(), r.bytes.begin(), r.bytes.end());
  }
  new_name.insert(new_name.end(), str_blob.begin(), str_blob.end());

  // Append replacement `name` table at 4-byte aligned EOF and update directory record!
  while ((buf.size() & 3u) != 0) buf.push_back(0);
  uint32_t new_off = static_cast<uint32_t>(buf.size());
  uint32_t new_len = static_cast<uint32_t>(new_name.size());
  buf.insert(buf.end(), new_name.begin(), new_name.end());
  while ((buf.size() & 3u) != 0) buf.push_back(0);

  uint32_t new_csum = sfnt_checksum(buf.data() + new_off, new_len);
  wr_be32(buf.data() + name_rec_off + 4, new_csum);
  wr_be32(buf.data() + name_rec_off + 8, new_off);
  wr_be32(buf.data() + name_rec_off + 12, new_len);

  std::ofstream out(dst_ttf, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
  return static_cast<bool>(out);
}

} // namespace urn::vfs

// SPDX-License-Identifier: Apache-2.0
//
// Standalone XRT command-sequencer ring runner for T-Accelerator (Alveo U200).
// Runs pre-compiled 1-stream (S0) or 2-stream (S0+S1) multi-segment ring kits
// on either a physical Alveo U200 board or Vitis hw_emu.
//
// Build (requires only C++17 + XRT):
//   g++ -std=c++17 -O3 -Wall -Wextra -I$XILINX_XRT/include t_accel_runner.cpp
//       -L$XILINX_XRT/lib -Wl,-rpath,$XILINX_XRT/lib -lxrt_coreutil -pthread
//       -o t_accel_runner
//
// Usage:
//   ./t_accel_runner --xclbin <file.xclbin> --kit <kit_dir>
//                    [--device-bdf <bdf>] [--kernel tiaccel_top] [--instance tiaccel_top_1]
//                    [--warmup 0] [--iterations 1] [--end-timeout-ms <ms>] [--dump <dir>]

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "xrt/experimental/xrt_ip.h"
#include "xrt/experimental/xrt_xclbin.h"
#include "xrt/xrt_bo.h"
#include "xrt/xrt_device.h"

namespace fs = std::filesystem;

namespace {

[[noreturn]] void fail(const std::string& msg) { throw std::runtime_error(msg); }

// ---------------------------------------------------------------------------
// Minimal self-contained JSON parser (no external dependencies)
// ---------------------------------------------------------------------------
struct Json;
using JsonArray = std::vector<Json>;
using JsonObject = std::map<std::string, Json>;

struct Json {
  std::variant<std::nullptr_t, bool, int64_t, uint64_t, double, std::string, JsonArray, JsonObject>
      v;

  bool is_obj() const { return std::holds_alternative<JsonObject>(v); }
  bool is_arr() const { return std::holds_alternative<JsonArray>(v); }
  bool is_str() const { return std::holds_alternative<std::string>(v); }
  const JsonObject& obj() const {
    if (!is_obj()) fail("json: expected object");
    return std::get<JsonObject>(v);
  }
  const JsonArray& arr() const {
    if (!is_arr()) fail("json: expected array");
    return std::get<JsonArray>(v);
  }
  const std::string& str() const {
    if (!is_str()) fail("json: expected string");
    return std::get<std::string>(v);
  }
  uint64_t u64() const {
    if (std::holds_alternative<uint64_t>(v)) return std::get<uint64_t>(v);
    if (std::holds_alternative<int64_t>(v)) {
      const int64_t x = std::get<int64_t>(v);
      if (x < 0) fail("json: expected non-negative integer");
      return static_cast<uint64_t>(x);
    }
    if (std::holds_alternative<double>(v)) return static_cast<uint64_t>(std::get<double>(v));
    fail("json: expected integer");
  }
  bool has(const std::string& k) const { return is_obj() && obj().count(k) > 0; }
  const Json& at(const std::string& k) const {
    const auto& o = obj();
    auto it = o.find(k);
    if (it == o.end()) fail("json: missing key '" + k + "'");
    return it->second;
  }
  std::string str_or(const std::string& k, const std::string& def) const {
    return has(k) ? at(k).str() : def;
  }
  uint64_t u64_or(const std::string& k, uint64_t def) const {
    return has(k) ? at(k).u64() : def;
  }
};

class JsonParser {
 public:
  explicit JsonParser(const std::string& s) : s_(s) {}
  Json parse() {
    skip_ws();
    Json out = parse_value();
    skip_ws();
    if (pos_ != s_.size()) fail("json: trailing characters");
    return out;
  }

 private:
  const std::string& s_;
  size_t pos_ = 0;

  void skip_ws() {
    while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
  }
  char peek() const {
    if (pos_ >= s_.size()) fail("json: unexpected EOF");
    return s_[pos_];
  }
  char get() {
    char c = peek();
    ++pos_;
    return c;
  }
  void expect(char c) {
    if (get() != c) fail(std::string("json: expected '") + c + "'");
  }
  std::string parse_string() {
    expect('"');
    std::string out;
    while (true) {
      char c = get();
      if (c == '"') return out;
      if (c == '\\') {
        char e = get();
        switch (e) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/': out.push_back('/'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            if (pos_ + 4 > s_.size()) fail("json: bad \\u escape");
            unsigned code = std::stoul(s_.substr(pos_, 4), nullptr, 16);
            pos_ += 4;
            if (code < 0x80) out.push_back(static_cast<char>(code));
            else fail("json: non-ASCII \\u escape unsupported");
            break;
          }
          default: fail("json: invalid escape");
        }
      } else {
        out.push_back(c);
      }
    }
  }
  Json parse_number() {
    size_t start = pos_;
    if (s_[pos_] == '-') ++pos_;
    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    bool is_float = false;
    if (pos_ < s_.size() && s_[pos_] == '.') {
      is_float = true;
      ++pos_;
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    std::string tok = s_.substr(start, pos_ - start);
    if (is_float) return Json{std::stod(tok)};
    if (!tok.empty() && tok[0] == '-') return Json{static_cast<int64_t>(std::stoll(tok))};
    return Json{static_cast<uint64_t>(std::stoull(tok))};
  }
  Json parse_value() {
    skip_ws();
    char c = peek();
    if (c == '"') return Json{parse_string()};
    if (c == '{') {
      get();
      JsonObject obj;
      skip_ws();
      if (peek() == '}') {
        get();
        return Json{std::move(obj)};
      }
      while (true) {
        skip_ws();
        std::string key = parse_string();
        skip_ws();
        expect(':');
        obj.emplace(std::move(key), parse_value());
        skip_ws();
        char sep = get();
        if (sep == '}') break;
        if (sep != ',') fail("json: expected ',' or '}'");
      }
      return Json{std::move(obj)};
    }
    if (c == '[') {
      get();
      JsonArray arr;
      skip_ws();
      if (peek() == ']') {
        get();
        return Json{std::move(arr)};
      }
      while (true) {
        arr.push_back(parse_value());
        skip_ws();
        char sep = get();
        if (sep == ']') break;
        if (sep != ',') fail("json: expected ',' or ']'");
      }
      return Json{std::move(arr)};
    }
    if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
      pos_ += 4;
      return Json{true};
    }
    if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
      pos_ += 5;
      return Json{false};
    }
    if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
      pos_ += 4;
      return Json{nullptr};
    }
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number();
    fail(std::string("json: unexpected character '") + c + "'");
  }
};

// ---------------------------------------------------------------------------
// Sequencer CSRs & ISA constants (minimal host-control subset)
// ---------------------------------------------------------------------------
constexpr uint32_t kRegKrnlStatus       = 0x001c;
constexpr uint32_t kRegSeqId            = 0x5800;
constexpr uint32_t kSeqIdExpected       = 0x53455131u;  // "SEQ1"
constexpr uint32_t kRegSeqCtrl          = 0x5804;
constexpr uint32_t kRegSeqStatus        = 0x5808;
constexpr uint32_t kRegSeqErr           = 0x580c;
constexpr uint32_t kRegSeqErrPc         = 0x5810;
constexpr uint32_t kRegSeqErrWordLo     = 0x5814;
constexpr uint32_t kRegSeqErrWordHi     = 0x5818;
constexpr uint32_t kRegSeqErrInfo       = 0x581c;
constexpr uint32_t kRegSeqOwner         = 0x5820;
constexpr uint32_t kRegSeqWdog          = 0x5824;
constexpr uint32_t kRegSeqWinBaseLo     = 0x5834;
constexpr uint32_t kRegSeqWinBaseHi     = 0x5838;
constexpr uint32_t kRegSeqWinSize       = 0x583c;
constexpr uint32_t kRegSeqS0RingBaseLo  = 0x5840;
constexpr uint32_t kRegSeqS0RingBaseHi  = 0x5844;
constexpr uint32_t kRegSeqS0RingSize    = 0x5848;
constexpr uint32_t kRegSeqS0RingTail    = 0x584c;
constexpr uint32_t kRegSeqS0RingHead    = 0x5850;
constexpr uint32_t kRegSeqS0NotifyLo    = 0x5854;
constexpr uint32_t kRegSeqS0NotifyHi    = 0x5858;
constexpr uint32_t kRegSeqS0Retired     = 0x585c;
constexpr uint32_t kRegSeqS0WaitStall   = 0x5860;
constexpr uint32_t kRegSeqS0IssueStall  = 0x5864;
constexpr uint32_t kRegSeqS1RingBaseLo  = 0x5880;
constexpr uint32_t kRegSeqS1RingBaseHi  = 0x5884;
constexpr uint32_t kRegSeqS1RingSize    = 0x5888;
constexpr uint32_t kRegSeqS1RingTail    = 0x588c;
constexpr uint32_t kRegSeqS1RingHead    = 0x5890;
constexpr uint32_t kRegSeqS1NotifyLo    = 0x5894;
constexpr uint32_t kRegSeqS1NotifyHi    = 0x5898;
constexpr uint32_t kRegSeqS1Retired     = 0x589c;
constexpr uint32_t kRegSeqS1WaitStall   = 0x58a0;
constexpr uint32_t kRegSeqS1IssueStall  = 0x58a4;

constexpr uint32_t kSeqOwner1Stream     = 0x000007f9u;  // S0: GR + ILDMC..RSPU
constexpr uint32_t kSeqOwner2Stream     = 0x04f80301u;  // S0: GR|SFU_RDMA|SFU, S1: ILDMC|TDMC|TOSC|TPU|TACC|RSPU
constexpr uint32_t kGrAllMask           = 0x00003fffu;

constexpr uint32_t kOpWr                = 0x1u;
constexpr uint32_t kOpWaitev            = 0x2u;
constexpr uint32_t kOpNotify            = 0x7u;
constexpr uint32_t kOpEnd               = 0x8u;
constexpr uint32_t kOpCall              = 0xcu;

constexpr uint32_t kEvCompletedBase     = 0u;
constexpr uint32_t kEvActivatedBase     = 16u;
constexpr uint32_t kEvGrDoneBase        = 32u;

constexpr uint32_t kStatusQuiescentBit  = 8u;
constexpr uint32_t kStatusHaltedBit     = 9u;
constexpr uint32_t kRecordNotifyBit     = 1u;
constexpr uint32_t kRecordEndBit        = 2u;
constexpr uint32_t kRecordMicLsb        = 8u;
constexpr uint32_t kS1EndFlag           = 0x80000000u;
constexpr uint32_t kSentinelFirst       = 0xa5a5a5a5u;
constexpr uint32_t kSentinelLast        = 0x5a5a5a5au;

// Window layout (matches command-sequencer contract)
constexpr uint64_t kRecord0Offset       = 0;
constexpr uint64_t kRecord1Offset       = 256;
constexpr uint64_t kReadOffset          = 4096;
constexpr uint32_t kReadSlots           = 4096;
constexpr uint64_t kRing0Offset         = kReadOffset + 4u * kReadSlots;  // 20480
constexpr uint32_t kRing0Entries        = 1024;
constexpr uint32_t kRing1Entries        = 1024;
constexpr uint32_t kDirectWordsLimit    = 64;
constexpr uint64_t kCallLengthMax       = (uint64_t{1} << 24) - 1;

// Banked engine consumer-bank parity descriptor
struct BankedEngine {
  const char* name;
  uint32_t ptr_reg;
  uint32_t eng_idx;  // COMPLETED(e,b)=2e+b, ACTIVATED(e,b)=16+2e+b
  int8_t gr_lsb0;    // first GR done bit pair (even), or -1
  int8_t gr_lsb1;    // second GR done bit pair (even), or -1
};

constexpr std::array<BankedEngine, 7> kBankedEngines = {{
    {"TDMC",     0x2004, 0,  2,  4},
    {"TOSC",     0x2804, 1, 12, -1},
    {"TPU",      0x3004, 2, -1, -1},
    {"TACC",     0x3804, 3,  6, -1},
    {"SFU_RDMA", 0x4004, 4, -1, -1},
    {"SFU",      0x4804, 5,  8, -1},
    {"RSPU",     0x5004, 6, 10, -1},
}};

uint64_t seq_word(uint32_t op, uint32_t arg, uint32_t addr, uint32_t imm) {
  return uint64_t{op} | (uint64_t{arg} << 8) | (uint64_t{addr} << 16) | (uint64_t{imm} << 32);
}

uint32_t swap_bit_pair(uint32_t v, int8_t lsb) {
  if (lsb < 0) return v;
  const uint32_t b0 = (v >> lsb) & 1u;
  const uint32_t b1 = (v >> (lsb + 1)) & 1u;
  if (b0 == b1) return v;
  return v ^ (3u << lsb);
}

void apply_bank_parity(std::vector<uint64_t>& words, const std::array<uint8_t, 7>& flip) {
  bool any_flip = false;
  for (uint8_t f : flip) any_flip = any_flip || (f != 0);
  if (!any_flip) return;

  for (uint64_t& w : words) {
    const uint32_t op = static_cast<uint32_t>(w) & 0xfu;
    if (op == kOpWr) {
      const uint32_t addr = static_cast<uint32_t>(w >> 16) & 0xffffu;
      if (addr == kRegKrnlStatus) {
        uint32_t imm = static_cast<uint32_t>(w >> 32);
        for (size_t i = 0; i < kBankedEngines.size(); ++i) {
          if (!flip[i]) continue;
          imm = swap_bit_pair(imm, kBankedEngines[i].gr_lsb0);
          imm = swap_bit_pair(imm, kBankedEngines[i].gr_lsb1);
        }
        w = (w & 0xffffffffull) | (uint64_t{imm} << 32);
      } else {
        for (size_t i = 0; i < kBankedEngines.size(); ++i) {
          if (flip[i] && addr == kBankedEngines[i].ptr_reg) {
            w ^= (uint64_t{1} << 32);
            break;
          }
        }
      }
    } else if (op == kOpWaitev) {
      const uint32_t ev = static_cast<uint32_t>(w >> 8) & 0xffu;
      for (size_t i = 0; i < kBankedEngines.size(); ++i) {
        if (!flip[i]) continue;
        const uint32_t e = kBankedEngines[i].eng_idx;
        const bool match_comp = (ev == kEvCompletedBase + 2 * e || ev == kEvCompletedBase + 2 * e + 1);
        const bool match_act  = (ev == kEvActivatedBase + 2 * e || ev == kEvActivatedBase + 2 * e + 1);
        const bool match_gr0  = (kBankedEngines[i].gr_lsb0 >= 0 &&
                                 (ev == kEvGrDoneBase + static_cast<uint32_t>(kBankedEngines[i].gr_lsb0) ||
                                  ev == kEvGrDoneBase + static_cast<uint32_t>(kBankedEngines[i].gr_lsb0) + 1));
        const bool match_gr1  = (kBankedEngines[i].gr_lsb1 >= 0 &&
                                 (ev == kEvGrDoneBase + static_cast<uint32_t>(kBankedEngines[i].gr_lsb1) ||
                                  ev == kEvGrDoneBase + static_cast<uint32_t>(kBankedEngines[i].gr_lsb1) + 1));
        if (match_comp || match_act || match_gr0 || match_gr1) {
          w ^= (uint64_t{1} << 8);
          break;
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// File & XRT helpers
// ---------------------------------------------------------------------------
std::vector<unsigned char> read_bytes(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) fail("cannot read " + p.string());
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string read_text(const fs::path& p) {
  std::ifstream in(p);
  if (!in) fail("cannot read " + p.string());
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_bytes(const fs::path& p, const void* data, size_t bytes) {
  std::ofstream out(p, std::ios::binary);
  out.write(static_cast<const char*>(data), static_cast<std::streamsize>(bytes));
  if (!out) fail("cannot write " + p.string());
}

std::string cu_instance_of(const std::string& ip_name) {
  const auto colon = ip_name.rfind(':');
  return colon == std::string::npos ? ip_name : ip_name.substr(colon + 1);
}

int arg_memory_group(const std::string& xclbin_path, const std::string& instance,
                     const std::string& arg_name, bool want_host) {
  const xrt::xclbin xclbin(xclbin_path);
  for (const auto& ip : xclbin.get_ips()) {
    if (cu_instance_of(ip.get_name()) != instance) continue;
    for (const auto& arg : ip.get_args()) {
      if (arg.get_name() != arg_name) continue;
      for (const auto& mem : arg.get_mems()) {
        if (!mem.get_used()) continue;
        const std::string tag = mem.get_tag();
        if (want_host && tag.rfind("HOST", 0) == 0) return mem.get_index();
        if (!want_host && tag.rfind("HOST", 0) != 0) return mem.get_index();
      }
    }
  }
  fail("cannot find memory bank for instance=" + instance + " arg=" + arg_name);
}

// ---------------------------------------------------------------------------
// Kit structures
// ---------------------------------------------------------------------------
struct Reloc {
  uint32_t word;
  uint32_t flags;  // bit 0: is_high, bits [7:1]: shift (0, 5, or 6)
  uint64_t offset;
};
static_assert(sizeof(Reloc) == 16);

struct PreambleOp {
  bool poll = false;
  uint32_t addr = 0;
  uint32_t value = 0;
  uint32_t mask = 0;
};

struct InitChunk {
  std::string name;
  uint64_t offset = 0;
  std::vector<unsigned char> data;
};

struct RestoreRegion {
  std::string name;
  uint64_t offset = 0;
  std::vector<unsigned char> data;
};

struct CheckRegion {
  std::string name;
  uint64_t offset = 0;
  bool poison = true;
  std::vector<unsigned char> expect;
};

struct ReadCheck {
  std::string name;
  uint32_t slot = 0;
  uint32_t value = 0;
};

struct Segment {
  std::vector<uint64_t> s0;
  std::vector<uint64_t> s1;
  std::vector<Reloc> s0_relocs;
  std::vector<Reloc> s1_relocs;
};

struct Kit {
  std::string name;
  int streams = 1;
  uint64_t ddr_bytes = 0;
  uint8_t poison_byte = 0xa5;
  std::vector<InitChunk> init_chunks;
  std::vector<RestoreRegion> restores;
  std::vector<PreambleOp> preamble;
  std::vector<Segment> segments;
  std::vector<CheckRegion> checks;
  std::vector<ReadCheck> read_checks;
};

std::vector<uint64_t> load_u64_bin(const fs::path& p, uint64_t expect_words) {
  const auto raw = read_bytes(p);
  if (raw.size() % 8 != 0 || raw.size() / 8 != expect_words)
    fail("word file size mismatch: " + p.string());
  std::vector<uint64_t> out(expect_words);
  if (expect_words) std::memcpy(out.data(), raw.data(), raw.size());
  return out;
}

std::vector<Reloc> load_relocs(const fs::path& p, uint64_t expect_count) {
  if (expect_count == 0) return {};
  const auto raw = read_bytes(p);
  if (raw.size() != expect_count * sizeof(Reloc))
    fail("reloc file size mismatch: " + p.string());
  std::vector<Reloc> out(expect_count);
  std::memcpy(out.data(), raw.data(), raw.size());
  return out;
}

Kit load_kit(const fs::path& dir) {
  Json root = JsonParser(read_text(dir / "kit.json")).parse();
  if (root.at("schema").str() != "t_accelerator.ring_kit.v1")
    fail("unsupported kit schema: " + root.at("schema").str());

  Kit kit;
  kit.name = root.at("name").str();
  kit.streams = static_cast<int>(root.at("streams").u64());
  if (kit.streams != 1 && kit.streams != 2) fail("kit streams must be 1 or 2");
  kit.ddr_bytes = root.at("ddr_bytes").u64();
  kit.poison_byte = static_cast<uint8_t>(root.u64_or("poison", 0xa5));

  if (root.has("init_chunks")) {
    for (const auto& c : root.at("init_chunks").arr()) {
      InitChunk ic;
      ic.name = c.str_or("name", c.at("file").str());
      ic.offset = c.at("offset").u64();
      ic.data = read_bytes(dir / c.at("file").str());
      if (ic.data.size() != c.at("bytes").u64() || ic.offset + ic.data.size() > kit.ddr_bytes)
        fail("init_chunk malformed: " + ic.name);
      kit.init_chunks.push_back(std::move(ic));
    }
  } else if (root.has("ddr_image")) {
    const auto& img = root.at("ddr_image");
    InitChunk ic;
    ic.name = "ddr_image";
    ic.offset = 0;
    ic.data = read_bytes(dir / img.at("file").str());
    if (ic.data.size() != img.at("bytes").u64() || ic.data.size() > kit.ddr_bytes)
      fail("ddr_image size disagrees with kit.json");
    kit.init_chunks.push_back(std::move(ic));
  } else {
    fail("kit requires ddr_image or init_chunks");
  }

  if (root.has("restore")) {
    for (const auto& r : root.at("restore").arr()) {
      RestoreRegion rr;
      rr.name = r.at("name").str();
      rr.offset = r.at("offset").u64();
      rr.data = read_bytes(dir / r.at("file").str());
      if (rr.data.size() != r.at("bytes").u64() || rr.offset + rr.data.size() > kit.ddr_bytes)
        fail("restore region malformed: " + rr.name);
      kit.restores.push_back(std::move(rr));
    }
  }

  if (root.has("preamble")) {
    for (const auto& entry : root.at("preamble").arr()) {
      const auto& a = entry.arr();
      PreambleOp op;
      const std::string kind = a.at(0).str();
      if (kind == "w" && a.size() == 3) {
        op.poll = false;
        op.addr = static_cast<uint32_t>(a[1].u64());
        op.value = static_cast<uint32_t>(a[2].u64());
      } else if (kind == "p" && a.size() == 4) {
        op.poll = true;
        op.addr = static_cast<uint32_t>(a[1].u64());
        op.mask = static_cast<uint32_t>(a[2].u64());
        op.value = static_cast<uint32_t>(a[3].u64());
      } else {
        fail("malformed preamble entry");
      }
      kit.preamble.push_back(op);
    }
  }

  for (const auto& s : root.at("segments").arr()) {
    Segment seg;
    const uint64_t n0 = s.at("s0_words").u64();
    seg.s0 = load_u64_bin(dir / s.at("s0_file").str(), n0);
    if (seg.s0.empty() || (seg.s0.back() & 0xfu) != kOpEnd)
      fail("segment S0 does not end with END");
    if (s.has("s0_reloc_file") && s.u64_or("s0_reloc_count", 0) > 0)
      seg.s0_relocs = load_relocs(dir / s.at("s0_reloc_file").str(), s.at("s0_reloc_count").u64());

    const uint64_t n1 = s.u64_or("s1_words", 0);
    if (n1 > 0) {
      if (kit.streams != 2) fail("segment has S1 words but kit.streams != 2");
      seg.s1 = load_u64_bin(dir / s.at("s1_file").str(), n1);
      if ((seg.s1.back() & 0xfu) != kOpNotify)
        fail("segment S1 does not end with NOTIFY");
      if (s.has("s1_reloc_file") && s.u64_or("s1_reloc_count", 0) > 0)
        seg.s1_relocs = load_relocs(dir / s.at("s1_reloc_file").str(), s.at("s1_reloc_count").u64());
    }
    kit.segments.push_back(std::move(seg));
  }
  if (kit.segments.empty()) fail("kit has no segments");

  for (const auto& c : root.at("checks").arr()) {
    CheckRegion cr;
    cr.name = c.at("name").str();
    cr.offset = c.at("offset").u64();
    cr.poison = c.has("poison") ? std::get<bool>(c.at("poison").v) : true;
    cr.expect = read_bytes(dir / c.at("file").str());
    if (cr.expect.size() != c.at("bytes").u64() || cr.offset + cr.expect.size() > kit.ddr_bytes)
      fail("check region malformed: " + cr.name);
    kit.checks.push_back(std::move(cr));
  }

  if (root.has("read_checks")) {
    for (const auto& rc : root.at("read_checks").arr()) {
      ReadCheck item;
      item.name = rc.at("name").str();
      item.slot = static_cast<uint32_t>(rc.at("slot").u64());
      item.value = static_cast<uint32_t>(rc.at("value").u64());
      if (item.slot >= kReadSlots) fail("read_check slot out of range: " + item.name);
      kit.read_checks.push_back(std::move(item));
    }
  }
  return kit;
}

void apply_relocs(std::vector<uint64_t>& words, const std::vector<Reloc>& relocs,
                  uint64_t ddr_base) {
  for (const Reloc& r : relocs) {
    if (r.word >= words.size()) fail("relocation word index out of range");
    const uint32_t shift = r.flags >> 1;
    const bool is_high = (r.flags & 1u) != 0;
    const uint64_t shifted = (ddr_base + r.offset) >> shift;
    const uint32_t imm = is_high ? static_cast<uint32_t>(shifted >> 32)
                                 : static_cast<uint32_t>(shifted & 0xffffffffu);
    words[r.word] = (words[r.word] & 0xffffffffull) | (uint64_t{imm} << 32);
  }
}

using Clock = std::chrono::steady_clock;

}  // namespace

int main(int argc, char** argv) {
  std::string xclbin, bdf, kernel = "tiaccel_top", instance = "tiaccel_top_1";
  fs::path kit_dir, dump_dir, dump_reads_path;
  int warmup = 0, iterations = 1;
  bool verbose = false;
  const bool is_emu = std::getenv("XCL_EMULATION_MODE") != nullptr &&
                      std::strlen(std::getenv("XCL_EMULATION_MODE")) > 0;
  uint64_t end_timeout_ms = is_emu ? 1800000ull : 10000ull;

  for (int i = 1; i < argc; ++i) {
    const std::string flag = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) fail("missing argument for " + flag);
      return argv[++i];
    };
    if (flag == "--xclbin") xclbin = next();
    else if (flag == "--kit") kit_dir = next();
    else if (flag == "--device-bdf") bdf = next();
    else if (flag == "--kernel") kernel = next();
    else if (flag == "--instance") instance = next();
    else if (flag == "--warmup") warmup = std::stoi(next());
    else if (flag == "--iterations") iterations = std::stoi(next());
    else if (flag == "--end-timeout-ms") end_timeout_ms = std::stoull(next());
    else if (flag == "--dump") dump_dir = next();
    else if (flag == "--dump-reads") dump_reads_path = next();
    else if (flag == "--verbose") verbose = true;
    else if (flag == "-h" || flag == "--help") {
      std::cout << "Usage: t_accel_runner --xclbin <file> --kit <dir> "
                   "[--device-bdf <bdf>] [--warmup W] [--iterations N] "
                   "[--end-timeout-ms MS] [--dump <dir>] [--verbose]\n";
      return 0;
    } else {
      std::cerr << "T_ACCEL_RUNNER_FAIL reason=unknown flag " << flag << "\n";
      return 2;
    }
  }

  if (xclbin.empty() || kit_dir.empty() || warmup < 0 || iterations < 1) {
    std::cerr << "T_ACCEL_RUNNER_FAIL reason=need --xclbin, --kit, --warmup>=0, --iterations>=1\n";
    return 2;
  }

  try {
    Kit kit = load_kit(kit_dir);

    xrt::device device = bdf.empty() ? xrt::device(0) : xrt::device(bdf);
    const xrt::uuid uuid = device.load_xclbin(xclbin);
    xrt::ip ip(device, uuid, kernel + ":{" + instance + "}");
    auto rd = [&](uint32_t addr) { return ip.read_register(addr); };
    auto wr = [&](uint32_t addr, uint32_t val) { ip.write_register(addr, val); };

    // Allocate 4 KiB-aligned DDR buffer on m01_axi bank.
    const int ddr_group = arg_memory_group(xclbin, instance, "memory_m01", false);
    xrt::bo ddr_backing(device, kit.ddr_bytes + 4096, ddr_group);
    const uint64_t ddr_shift = (uint64_t{0} - ddr_backing.address()) & 0xfffu;
    xrt::bo ddr(ddr_backing, kit.ddr_bytes, ddr_shift);
    const uint64_t ddr_base = ddr.address();
    if ((ddr_base >> 32) != ((ddr_base + kit.ddr_bytes - 1) >> 32))
      fail("DDR buffer straddles a 4 GiB boundary; cannot safely relocate elided HI writes");
    auto* ddr_host = ddr.map<unsigned char*>();
    std::memset(ddr_host, 0, kit.ddr_bytes);
    for (const auto& ic : kit.init_chunks)
      std::memcpy(ddr_host + ic.offset, ic.data.data(), ic.data.size());
    ddr.sync(XCL_BO_SYNC_BO_TO_DEVICE);

    // Relocate all segment words once for this DDR base.
    uint64_t max_seg_words = 0;
    uint64_t total_s0_words = 0, total_s1_words = 0;
    for (Segment& seg : kit.segments) {
      apply_relocs(seg.s0, seg.s0_relocs, ddr_base);
      apply_relocs(seg.s1, seg.s1_relocs, ddr_base);
      max_seg_words = std::max<uint64_t>(max_seg_words, seg.s0.size() + seg.s1.size() + 16);
      total_s0_words += seg.s0.size();
      total_s1_words += seg.s1.size();
    }

    // Allocate 4 KiB-aligned HOST[0] window for records, READ slots, rings, CALL buffer.
    const uint64_t ring1_off = kRing0Offset + uint64_t{kRing0Entries} * 8u;
    const uint64_t call_off =
        ring1_off + (kit.streams == 2 ? uint64_t{kRing1Entries} * 8u : 0u);
    const uint64_t call_words = std::max<uint64_t>(max_seg_words, 1024);
    const uint64_t window_bytes = ((call_off + call_words * 8u) + 0xfffu) & ~uint64_t{0xfffu};
    const int host_group = arg_memory_group(xclbin, instance, "memory_host", true);
    xrt::bo window(device, window_bytes, xrt::bo::flags::host_only, host_group);
    auto* win = window.map<unsigned char*>();
    std::memset(win, 0, window_bytes);
    window.sync(XCL_BO_SYNC_BO_TO_DEVICE);
    const uint64_t win_base = window.address();
    if (win_base & 0xfffu) fail("host window is not 4 KiB aligned");

    // Verify idle command sequencer.
    const uint32_t seq_id = rd(kRegSeqId);
    if (seq_id != kSeqIdExpected)
      fail("unexpected SEQ_ID 0x" + std::to_string(seq_id) + " (expected 0x53455131)");
    const uint32_t st = rd(kRegSeqStatus);
    if (rd(kRegSeqErr) != 0 || (st & (1u << kStatusHaltedBit)) ||
        (st & 0x77u) != 0 || !(st & (1u << kStatusQuiescentBit)))
      fail("command sequencer is not idle and clean (reset kernel before running)");
    if (rd(kRegSeqWdog) == 0) fail("SEQ_WDOG is 0");

    // Run MMIO preamble (XDA LUT profile loads, MIC arbitration) while sequencer is disabled.
    if (verbose) std::cout << "[verbose] running preamble (" << kit.preamble.size() << " ops)..." << std::endl;
    for (const auto& op : kit.preamble) {
      if (!op.poll) {
        wr(op.addr, op.value);
      } else {
        const auto deadline = Clock::now() + std::chrono::milliseconds(is_emu ? 60000 : 1000);
        while ((rd(op.addr) & op.mask) != op.value) {
          if (Clock::now() > deadline) fail("preamble poll timed out at reg 0x" + std::to_string(op.addr));
        }
      }
    }
    if (verbose) std::cout << "[verbose] preamble done, configuring sequencer (streams=" << kit.streams << ")" << std::endl;

    // Configure command sequencer.
    wr(kRegSeqOwner, kit.streams == 2 ? kSeqOwner2Stream : kSeqOwner1Stream);
    wr(kRegSeqWinBaseLo, static_cast<uint32_t>(win_base));
    wr(kRegSeqWinBaseHi, static_cast<uint32_t>(win_base >> 32));
    wr(kRegSeqWinSize, static_cast<uint32_t>(window_bytes));
    const uint64_t ring0_dev = win_base + kRing0Offset;
    const uint64_t rec0_dev  = win_base + kRecord0Offset;
    wr(kRegSeqS0RingBaseLo, static_cast<uint32_t>(ring0_dev));
    wr(kRegSeqS0RingBaseHi, static_cast<uint32_t>(ring0_dev >> 32));
    wr(kRegSeqS0RingSize, kRing0Entries);
    wr(kRegSeqS0NotifyLo, static_cast<uint32_t>(rec0_dev));
    wr(kRegSeqS0NotifyHi, static_cast<uint32_t>(rec0_dev >> 32));
    if (kit.streams == 2) {
      const uint64_t ring1_dev = win_base + ring1_off;
      const uint64_t rec1_dev  = win_base + kRecord1Offset;
      wr(kRegSeqS1RingBaseLo, static_cast<uint32_t>(ring1_dev));
      wr(kRegSeqS1RingBaseHi, static_cast<uint32_t>(ring1_dev >> 32));
      wr(kRegSeqS1RingSize, kRing1Entries);
      wr(kRegSeqS1NotifyLo, static_cast<uint32_t>(rec1_dev));
      wr(kRegSeqS1NotifyHi, static_cast<uint32_t>(rec1_dev >> 32));
    }
    if (rd(kRegSeqErr) != 0) fail("sequencer rejected configuration");

    uint32_t tail0 = rd(kRegSeqS0RingHead);
    uint32_t tail1 = kit.streams == 2 ? rd(kRegSeqS1RingHead) : 0;
    wr(kRegKrnlStatus, kGrAllMask);  // clear stale GR done bits (W1C)
    wr(kRegSeqCtrl, kit.streams == 2 ? 3u : 1u);
    if (rd(kRegSeqErr) != 0) fail("sequencer failed to enable");

    auto* ring0 = reinterpret_cast<uint64_t*>(win + kRing0Offset);
    auto* ring1 = reinterpret_cast<uint64_t*>(win + ring1_off);
    auto* call_buf = reinterpret_cast<uint64_t*>(win + call_off);
    auto* rec0 = reinterpret_cast<volatile uint64_t*>(win + kRecord0Offset);
    auto* rec1 = reinterpret_cast<volatile uint64_t*>(win + kRecord1Offset);

    bool have_seq0 = false, have_seq1 = false;
    uint32_t last_seq0 = 0, last_seq1 = 0;

    auto poison_record = [&](volatile uint64_t* r) {
      r[0] = (uint64_t{kSentinelFirst} << 32) | kSentinelFirst;
      r[1] = 0;
      r[7] = (uint64_t{kSentinelLast} << 32) | kSentinelLast;
    };

    auto read_beat = [&](volatile uint64_t* r, bool& have_seq, uint32_t& last_seq,
                         uint32_t& out_val, uint32_t& out_status) -> bool {
      const uint64_t first = r[0], last = r[7], status = r[1];
      std::atomic_thread_fence(std::memory_order_acquire);
      if (r[0] != first || r[7] != last || r[1] != status) return false;
      const uint32_t seq = static_cast<uint32_t>(first >> 32);
      if (seq != static_cast<uint32_t>(last >> 32) || seq == kSentinelFirst) return false;
      if (have_seq && seq == last_seq) return false;
      have_seq = true;
      last_seq = seq;
      out_val = static_cast<uint32_t>(first);
      out_status = static_cast<uint32_t>(status >> 32);
      if ((out_status >> kRecordMicLsb) & 3u)
        fail("MIC error reported in sequencer record");
      return true;
    };

    auto wait_ring_space = [&](uint32_t head_reg, uint32_t tail, uint32_t entries, uint32_t need) {
      const auto deadline = Clock::now() + std::chrono::milliseconds(end_timeout_ms);
      while (entries - (tail - rd(head_reg)) < need) {
        if (Clock::now() > deadline) fail("ring did not drain");
      }
    };

    auto run_segment = [&](const std::vector<uint64_t>& s0, const std::vector<uint64_t>& s1,
                           size_t seg_idx) {
      const uint32_t end_val = static_cast<uint32_t>(s0.back() >> 32);
      const bool has_s1 = !s1.empty();
      poison_record(rec0);
      if (has_s1) poison_record(rec1);

      uint64_t call_cursor = 0;

      // Stage S1 words first (if two-stream segment).
      uint32_t s1_push = 0;
      if (has_s1) {
        if (s1.size() <= kDirectWordsLimit) {
          wait_ring_space(kRegSeqS1RingHead, tail1, kRing1Entries, static_cast<uint32_t>(s1.size()));
          for (size_t i = 0; i < s1.size(); ++i)
            ring1[(tail1 + i) % kRing1Entries] = s1[i];
          s1_push = static_cast<uint32_t>(s1.size());
        } else {
          if (s1.size() > kCallLengthMax) fail("S1 segment exceeds CALL limit");
          wait_ring_space(kRegSeqS1RingHead, tail1, kRing1Entries, 1);
          std::memcpy(call_buf + call_cursor, s1.data(), s1.size() * 8);
          const uint64_t woff = (call_off / 8u) + call_cursor;
          const uint64_t len = s1.size();
          ring1[tail1 % kRing1Entries] =
              seq_word(kOpCall, static_cast<uint32_t>(len & 0xffu),
                       static_cast<uint32_t>(len >> 8), static_cast<uint32_t>(woff));
          call_cursor += len;
          s1_push = 1;
        }
      }

      // Stage S0 words (body via CALL + END in ring, or all direct in ring).
      uint32_t s0_push = 0;
      if (s0.size() <= kDirectWordsLimit) {
        wait_ring_space(kRegSeqS0RingHead, tail0, kRing0Entries, static_cast<uint32_t>(s0.size()));
        for (size_t i = 0; i < s0.size(); ++i)
          ring0[(tail0 + i) % kRing0Entries] = s0[i];
        s0_push = static_cast<uint32_t>(s0.size());
      } else {
        const uint64_t body_len = s0.size() - 1;
        if (body_len > kCallLengthMax) fail("S0 segment exceeds CALL limit");
        wait_ring_space(kRegSeqS0RingHead, tail0, kRing0Entries, 2);
        std::memcpy(call_buf + call_cursor, s0.data(), body_len * 8);
        const uint64_t woff = (call_off / 8u) + call_cursor;
        ring0[tail0 % kRing0Entries] =
            seq_word(kOpCall, static_cast<uint32_t>(body_len & 0xffu),
                     static_cast<uint32_t>(body_len >> 8), static_cast<uint32_t>(woff));
        ring0[(tail0 + 1) % kRing0Entries] = s0.back();
        call_cursor += body_len;
        s0_push = 2;
      }

      std::atomic_thread_fence(std::memory_order_seq_cst);
      if (is_emu) window.sync(XCL_BO_SYNC_BO_TO_DEVICE);

      // Ring doorbells: S1 first, then S0.
      if (has_s1) {
        tail1 += s1_push;
        wr(kRegSeqS1RingTail, tail1);
      }
      tail0 += s0_push;
      wr(kRegSeqS0RingTail, tail0);

      // Wait for S0 END record (and S1 NOTIFY record if two-stream).
      const auto begin = Clock::now();
      const auto deadline = begin + std::chrono::milliseconds(end_timeout_ms);
      bool end0 = false, end1 = !has_s1;
      while (!(end0 && end1)) {
        if (is_emu) window.sync(XCL_BO_SYNC_BO_FROM_DEVICE, 512, 0);
        uint32_t val = 0, status = 0;
        if (!end0 && read_beat(rec0, have_seq0, last_seq0, val, status)) {
          if (status & (1u << kRecordEndBit)) {
            if (val != end_val)
              fail("segment " + std::to_string(seg_idx) + ": END value mismatch");
            end0 = true;
          }
        }
        if (!end1 && read_beat(rec1, have_seq1, last_seq1, val, status)) {
          const uint32_t want1 = kS1EndFlag | end_val;
          if ((status & (1u << kRecordEndBit)) || !(status & (1u << kRecordNotifyBit)) ||
              val != want1)
            fail("segment " + std::to_string(seg_idx) + ": unexpected S1 NOTIFY record");
          end1 = true;
        }
        if (Clock::now() > deadline) {
          std::ostringstream oss;
          oss << "segment " << seg_idx << " timed out: seq_status=0x" << std::hex
              << rd(kRegSeqStatus) << " seq_err=0x" << rd(kRegSeqErr) << " err_pc=" << std::dec
              << rd(kRegSeqErrPc) << " err_info=0x" << std::hex << rd(kRegSeqErrInfo)
              << " s0_ret=" << std::dec << rd(kRegSeqS0Retired)
              << " s0_head=" << rd(kRegSeqS0RingHead) << " s0_tail=" << tail0;
          if (kit.streams == 2)
            oss << " s1_ret=" << rd(kRegSeqS1Retired)
                << " s1_head=" << rd(kRegSeqS1RingHead) << " s1_tail=" << tail1;
          fail(oss.str());
        }
        if (is_emu) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        else if (Clock::now() - begin > std::chrono::microseconds(50)) std::this_thread::yield();
      }
      if (rd(kRegSeqErr) != 0) fail("sequencer error after segment " + std::to_string(seg_idx));
      if (verbose)
        std::cout << "[verbose] segment " << seg_idx << "/" << kit.segments.size()
                  << " done (s0_words=" << s0.size() << " s1_words=" << s1.size()
                  << " s0_ret=" << rd(kRegSeqS0Retired) << ")" << std::endl;
    };

    const int total_runs = warmup + iterations;
    std::vector<double> timed_ms;
    timed_ms.reserve(static_cast<size_t>(iterations));
    bool all_pass = true;

    for (int run = 0; run < total_runs; ++run) {
      const bool is_warmup = run < warmup;

      // Restore mutable DDR regions (e.g. KV state) before each iteration.
      for (const auto& rr : kit.restores) {
        std::memcpy(ddr_host + rr.offset, rr.data.data(), rr.data.size());
        ddr.sync(XCL_BO_SYNC_BO_TO_DEVICE, rr.data.size(), rr.offset);
      }

      // Poison checked output regions so stale data cannot false-pass.
      for (const auto& ck : kit.checks) {
        if (!ck.poison) continue;
        std::memset(ddr_host + ck.offset, kit.poison_byte, ck.expect.size());
        ddr.sync(XCL_BO_SYNC_BO_TO_DEVICE, ck.expect.size(), ck.offset);
      }

      // Read current consumer bank parity of all 7 banked engines.
      std::array<uint8_t, 7> flip{};
      for (size_t i = 0; i < kBankedEngines.size(); ++i)
        flip[i] = static_cast<uint8_t>((rd(kBankedEngines[i].ptr_reg) >> 16) & 1u);

      // Prepare parity-adjusted segment copies outside the timed window.
      std::vector<std::vector<uint64_t>> s0_run(kit.segments.size());
      std::vector<std::vector<uint64_t>> s1_run(kit.segments.size());
      for (size_t s = 0; s < kit.segments.size(); ++s) {
        s0_run[s] = kit.segments[s].s0;
        s1_run[s] = kit.segments[s].s1;
        apply_bank_parity(s0_run[s], flip);
        apply_bank_parity(s1_run[s], flip);
      }

      const uint32_t r0_before = rd(kRegSeqS0Retired);
      const uint32_t w0_before = rd(kRegSeqS0WaitStall);
      const uint32_t i0_before = rd(kRegSeqS0IssueStall);
      const uint32_t r1_before = kit.streams == 2 ? rd(kRegSeqS1Retired) : 0;
      const uint32_t w1_before = kit.streams == 2 ? rd(kRegSeqS1WaitStall) : 0;
      const uint32_t i1_before = kit.streams == 2 ? rd(kRegSeqS1IssueStall) : 0;

      const auto t0 = Clock::now();
      for (size_t s = 0; s < kit.segments.size(); ++s)
        run_segment(s0_run[s], s1_run[s], s);
      const auto t1 = Clock::now();
      const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

      const uint32_t s0_ret = rd(kRegSeqS0Retired) - r0_before;
      const uint32_t s0_wait = rd(kRegSeqS0WaitStall) - w0_before;
      const uint32_t s0_issue = rd(kRegSeqS0IssueStall) - i0_before;
      const uint32_t s1_ret = kit.streams == 2 ? rd(kRegSeqS1Retired) - r1_before : 0;
      const uint32_t s1_wait = kit.streams == 2 ? rd(kRegSeqS1WaitStall) - w1_before : 0;
      const uint32_t s1_issue = kit.streams == 2 ? rd(kRegSeqS1IssueStall) - i1_before : 0;

      // Byte-exact output verification.
      size_t failed_checks = 0;
      for (const auto& ck : kit.checks) {
        ddr.sync(XCL_BO_SYNC_BO_FROM_DEVICE, ck.expect.size(), ck.offset);
        const unsigned char* got = ddr_host + ck.offset;
        if (!dump_dir.empty() && run + 1 == total_runs) {
          fs::create_directories(dump_dir);
          write_bytes(dump_dir / (ck.name + ".bin"), got, ck.expect.size());
        }
        size_t bad = 0, first = ck.expect.size();
        for (size_t b = 0; b < ck.expect.size(); ++b) {
          if (got[b] != ck.expect[b]) {
            ++bad;
            if (first == ck.expect.size()) first = b;
          }
        }
        if (bad > 0) {
          ++failed_checks;
          std::cerr << "T_ACCEL_CHECK_FAIL run=" << run << " check=" << ck.name
                    << " bad_bytes=" << bad << "/" << ck.expect.size()
                    << " first_byte=" << first << " want=0x" << std::hex
                    << unsigned(ck.expect[first]) << " got=0x" << unsigned(got[first])
                    << std::dec << "\n";
        }
      }

      if (!dump_reads_path.empty() && run + 1 == total_runs) {
        if (is_emu) window.sync(XCL_BO_SYNC_BO_FROM_DEVICE, 4u * kReadSlots, kReadOffset);
        std::atomic_thread_fence(std::memory_order_acquire);
        write_bytes(dump_reads_path, win + kReadOffset, 4u * kReadSlots);
      }
      if (!kit.read_checks.empty()) {
        if (is_emu) window.sync(XCL_BO_SYNC_BO_FROM_DEVICE, 4u * kReadSlots, kReadOffset);
        std::atomic_thread_fence(std::memory_order_acquire);
        const auto* slots = reinterpret_cast<const volatile uint32_t*>(win + kReadOffset);
        for (const auto& rc : kit.read_checks) {
          const uint32_t got = slots[rc.slot];
          if (got != rc.value) {
            ++failed_checks;
            std::cerr << "T_ACCEL_READ_CHECK_FAIL run=" << run << " check=" << rc.name
                      << " slot=" << rc.slot << " want=0x" << std::hex << rc.value
                      << " got=0x" << got << std::dec << "\n";
          }
        }
      }

      if (failed_checks > 0) all_pass = false;
      if (!is_warmup) timed_ms.push_back(elapsed_ms);

      std::cout << (is_warmup ? "T_ACCEL_WARMUP" : "T_ACCEL_ITER")
                << " index=" << (is_warmup ? run : run - warmup)
                << " ms=" << std::fixed << std::setprecision(3) << elapsed_ms
                << " checks_ok=" << (kit.checks.size() + kit.read_checks.size() - failed_checks)
                << "/" << (kit.checks.size() + kit.read_checks.size())
                << " s0_retired=" << s0_ret << " s0_wait=" << s0_wait << " s0_issue=" << s0_issue;
      if (kit.streams == 2)
        std::cout << " s1_retired=" << s1_ret << " s1_wait=" << s1_wait << " s1_issue=" << s1_issue;
      std::cout << "\n";
    }

    wr(kRegSeqCtrl, 0);

    std::sort(timed_ms.begin(), timed_ms.end());
    double sum = 0.0;
    for (double x : timed_ms) sum += x;
    const double min_ms = timed_ms.front();
    const double median_ms = timed_ms[timed_ms.size() / 2];
    const double mean_ms = sum / static_cast<double>(timed_ms.size());

    std::cout << (all_pass ? "T_ACCEL_RUNNER_PASS" : "T_ACCEL_RUNNER_FAIL")
              << " kit=" << kit.name << " mode=" << (is_emu ? "hw_emu" : "hw")
              << " streams=" << kit.streams << " segments=" << kit.segments.size()
              << " s0_words=" << total_s0_words << " s1_words=" << total_s1_words
              << " iterations=" << iterations
              << " min_ms=" << std::fixed << std::setprecision(3) << min_ms
              << " median_ms=" << median_ms << " mean_ms=" << mean_ms
              << " ddr_base=0x" << std::hex << ddr_base << std::dec << "\n";
    return all_pass ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "T_ACCEL_RUNNER_FAIL reason=" << e.what() << "\n";
    return 1;
  }
}

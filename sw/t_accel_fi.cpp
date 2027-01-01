// SPDX-License-Identifier: Apache-2.0
//
// Standalone persistent XRT runner for T-Accelerator 4K frame interpolation.
// Loads a sanitized t_accelerator.fi_kit.v1 package and serves line commands:
//   WRITE <input_name> <raw_file>
//   RUN
//   READ  <output_name> <raw_file>
//   QUIT
//
// Build (C++17 + AMD XRT):
//   make -C sw t_accel_fi

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "xrt/experimental/xrt_ip.h"
#include "xrt/experimental/xrt_xclbin.h"
#include "xrt/xrt_bo.h"
#include "xrt/xrt_device.h"

namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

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
// Hardware CSRs & sequencer constants
// ---------------------------------------------------------------------------
constexpr uint32_t kRegEngineStateId    = 0x0000;
constexpr uint32_t kEngineStateIdExpect = 0x47525333u;  // "GRS3"
constexpr uint32_t kRegKrnlStatus       = 0x0008;
constexpr uint32_t kRegEngineState      = 0x000c;
constexpr uint32_t kRegEngineStateHi    = 0x0010;
constexpr uint32_t kRegDramBaseHi       = 0x201c;
constexpr uint32_t kDramWindowShift     = 37u;
constexpr uint64_t kDramWindowMask      = (uint64_t{1} << kDramWindowShift) - 1ull;

constexpr uint32_t kRegSeqId            = 0xd000;
constexpr uint32_t kSeqIdExpected       = 0x53455131u;  // "SEQ1"
constexpr uint32_t kRegSeqCtrl          = 0xd004;
constexpr uint32_t kRegSeqStatus        = 0xd008;
constexpr uint32_t kRegSeqErr           = 0xd00c;
constexpr uint32_t kRegSeqErrPc         = 0xd010;
constexpr uint32_t kRegSeqErrInfo       = 0xd01c;
constexpr uint32_t kRegSeqOwner         = 0xd020;
constexpr uint32_t kRegSeqWdog          = 0xd024;
constexpr uint32_t kRegSeqWinBaseLo     = 0xd034;
constexpr uint32_t kRegSeqWinBaseHi     = 0xd038;
constexpr uint32_t kRegSeqWinSize       = 0xd03c;
constexpr uint32_t kRegSeqS0RingBaseLo  = 0xd040;
constexpr uint32_t kRegSeqS0RingBaseHi  = 0xd044;
constexpr uint32_t kRegSeqS0RingSize    = 0xd048;
constexpr uint32_t kRegSeqS0RingTail    = 0xd04c;
constexpr uint32_t kRegSeqS0RingHead    = 0xd050;
constexpr uint32_t kRegSeqS0NotifyLo    = 0xd054;
constexpr uint32_t kRegSeqS0NotifyHi    = 0xd058;
constexpr uint32_t kRegSeqS0Retired     = 0xd05c;
constexpr uint32_t kRegSeqS1RingBaseLo  = 0xd080;
constexpr uint32_t kRegSeqS1RingBaseHi  = 0xd084;
constexpr uint32_t kRegSeqS1RingSize    = 0xd088;
constexpr uint32_t kRegSeqS1RingTail    = 0xd08c;
constexpr uint32_t kRegSeqS1RingHead    = 0xd090;
constexpr uint32_t kRegSeqS1NotifyLo    = 0xd094;
constexpr uint32_t kRegSeqS1NotifyHi    = 0xd098;
constexpr uint32_t kRegSeqS1Retired     = 0xd09c;

constexpr uint32_t kSeqOwner1Stream     = 0x00001ff9u;
constexpr uint32_t kGrAllMask           = 0x0000ffffu;
constexpr uint32_t kOpCall              = 0xcu;
constexpr uint32_t kStatusQuiescentBit  = 8u;
constexpr uint32_t kStatusHaltedBit     = 9u;
constexpr uint32_t kRecordNotifyBit     = 1u << 1u;
constexpr uint32_t kRecordEndBit        = 1u << 2u;
constexpr uint32_t kRecordMicLsb        = 8u;
constexpr uint32_t kSentinelFirst       = 0xa5a5a5a5u;
constexpr uint32_t kSentinelLast        = 0x5a5a5a5au;

constexpr uint64_t kRecord0Offset       = 0;
constexpr uint64_t kRecord1Offset       = 256;
constexpr uint64_t kRing0Offset         = 20480;
constexpr uint32_t kRingEntries         = 1024;
constexpr size_t   kSurfaceBytes        = 64;
constexpr size_t   kHeadLanes           = 16;

uint64_t align64(uint64_t v) { return (v + 63u) & ~uint64_t{63u}; }
uint64_t align4k(uint64_t v) { return (v + 0xfffu) & ~uint64_t{0xfffu}; }

uint32_t address_word(uint64_t byte_addr) {
  return static_cast<uint32_t>((byte_addr & kDramWindowMask) >> 5u);
}

uint64_t seq_word(uint32_t op, uint32_t arg, uint32_t addr, uint32_t imm) {
  return uint64_t{op} | (uint64_t{arg} << 8) | (uint64_t{addr} << 16) | (uint64_t{imm} << 32);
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

std::vector<uint64_t> read_u64_vec(const fs::path& p, uint64_t expected_words) {
  auto raw = read_bytes(p);
  if (raw.size() != expected_words * 8u)
    fail("word file size mismatch: " + p.string());
  std::vector<uint64_t> out(static_cast<size_t>(expected_words));
  if (expected_words > 0) std::memcpy(out.data(), raw.data(), raw.size());
  return out;
}

std::string cu_instance_of(const std::string& ip_name) {
  const auto colon = ip_name.rfind(':');
  return colon == std::string::npos ? ip_name : ip_name.substr(colon + 1);
}

std::pair<std::string, std::string> discover_kernel_instance(const std::string& xclbin_path) {
  const xrt::xclbin xclbin(xclbin_path);
  for (const auto& ip : xclbin.get_ips()) {
    const std::string full = ip.get_name();
    const auto colon = full.find(':');
    if (colon == std::string::npos) continue;
    for (const auto& arg : ip.get_args()) {
      if (arg.get_name() == "memory_m01") {
        return {full.substr(0, colon), full.substr(colon + 1)};
      }
    }
  }
  fail("cannot auto-discover accelerator kernel in xclbin; pass --kernel and --instance");
}

int arg_memory_group(const std::string& xclbin_path, const std::string& instance,
                     const std::string& arg_name, bool want_host, int fallback) {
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
  return fallback;
}

// ---------------------------------------------------------------------------
// FI kit structures
// ---------------------------------------------------------------------------
struct PreambleOp {
  bool poll = false;
  uint32_t addr = 0;
  uint32_t value = 0;
  uint32_t mask = 0;
};

struct RelocPair {
  uint64_t word = 0;
  uint64_t offset = 0;
};

struct RingProg {
  std::vector<uint64_t> words;
  std::vector<RelocPair> relocs;
};

struct Region {
  uint64_t offset = 0;
  uint64_t bytes = 0;
  uint64_t y0 = 0;
  uint64_t y1 = 0;
  uint64_t element0 = 0;
};

struct FiKit {
  int height = 0;
  int width = 0;
  int dim_8 = 0;
  int dim_16 = 0;
  std::string conv0_layout;
  uint64_t ddr_bytes = 0;
  uint32_t owner_s0 = 0;
  uint32_t owner_s1 = 0;
  std::vector<unsigned char> ddr_image;
  std::vector<PreambleOp> preamble;
  RingProg preload;
  RingProg ring_s0;
  RingProg ring_s1;
  std::map<std::string, std::vector<Region>> inputs;
  std::map<std::string, std::vector<Region>> outputs;
};

RingProg load_ring_prog(const fs::path& kit_dir, const Json& j) {
  RingProg rp;
  const uint64_t nwords = j.at("words").u64();
  rp.words = read_u64_vec(kit_dir / j.at("file").str(), nwords);
  for (const auto& r : j.at("relocations").arr()) {
    const auto& a = r.arr();
    if (a.size() != 2) fail("relocation entry must have 2 elements");
    const uint64_t idx = a[0].u64();
    if (idx >= rp.words.size()) fail("relocation word index out of range");
    rp.relocs.push_back({idx, a[1].u64()});
  }
  return rp;
}

FiKit load_fi_kit(const fs::path& kit_dir) {
  const Json root = JsonParser(read_text(kit_dir / "fi_kit.json")).parse();
  if (root.at("schema").str() != "t_accelerator.fi_kit.v1")
    fail("unsupported fi_kit schema");
  FiKit kit;
  const auto& intr = root.at("internal").arr();
  if (intr.size() != 2) fail("internal must be [H, W]");
  kit.height = static_cast<int>(intr[0].u64());
  kit.width = static_cast<int>(intr[1].u64());
  kit.dim_8 = static_cast<int>(root.at("dim_8").u64());
  kit.dim_16 = static_cast<int>(root.at("dim_16").u64());
  kit.conv0_layout = root.str_or("conv0_layout", "im2col");
  kit.ddr_bytes = root.at("ddr_bytes").u64();
  kit.owner_s0 = static_cast<uint32_t>(root.at("owner_s0").u64());
  kit.owner_s1 = static_cast<uint32_t>(root.at("owner_s1").u64());
  kit.ddr_image = read_bytes(kit_dir / "ddr.bin");
  if (kit.ddr_image.size() > kit.ddr_bytes) fail("ddr.bin exceeds ddr_bytes");

  for (const auto& p : root.at("preamble").arr()) {
    const auto& a = p.arr();
    if (a.empty()) fail("empty preamble entry");
    const std::string kind = a[0].str();
    if (kind == "w") {
      if (a.size() != 3) fail("preamble 'w' expects 3 elements");
      kit.preamble.push_back({false, static_cast<uint32_t>(a[1].u64()),
                              static_cast<uint32_t>(a[2].u64()), 0u});
    } else if (kind == "p") {
      if (a.size() != 4) fail("preamble 'p' expects 4 elements");
      kit.preamble.push_back({true, static_cast<uint32_t>(a[1].u64()),
                              static_cast<uint32_t>(a[3].u64()),
                              static_cast<uint32_t>(a[2].u64())});
    } else {
      fail("unknown preamble op: " + kind);
    }
  }

  kit.preload = load_ring_prog(kit_dir, root.at("preload"));
  kit.ring_s0 = load_ring_prog(kit_dir, root.at("ring_s0"));
  kit.ring_s1 = load_ring_prog(kit_dir, root.at("ring_s1"));
  if (kit.ring_s0.words.size() < 2 || kit.ring_s1.words.size() < 2)
    fail("ring programs must have at least 2 words");

  auto load_regions = [](const Json& map_j) {
    std::map<std::string, std::vector<Region>> out;
    for (const auto& [name, val] : map_j.obj()) {
      std::vector<Region> list;
      for (const auto& r : val.arr()) {
        list.push_back({r.at("offset").u64(), r.at("bytes").u64(),
                        r.u64_or("y0", 0), r.u64_or("y1", 0),
                        r.u64_or("element0", 0)});
      }
      out.emplace(name, std::move(list));
    }
    return out;
  };
  kit.inputs = load_regions(root.at("inputs"));
  kit.outputs = load_regions(root.at("outputs"));
  return kit;
}

void patch_relocs(std::vector<uint64_t>& words, const std::vector<RelocPair>& relocs,
                  uint64_t ddr_base) {
  for (const auto& r : relocs)
    words[static_cast<size_t>(r.word)] |= uint64_t{address_word(ddr_base + r.offset)} << 32u;
}

void arm_record(volatile uint64_t* r) {
  std::memset(const_cast<uint64_t*>(r), 0, 64);
  r[0] = uint64_t{kSentinelFirst} << 32u;
  r[7] = uint64_t{kSentinelLast} << 32u;
}

bool record_landed(volatile uint64_t* r, uint32_t bit) {
  const uint64_t w0 = r[0], w1 = r[1], w7 = r[7];
  std::atomic_thread_fence(std::memory_order_acquire);
  if (r[0] != w0 || r[1] != w1 || r[7] != w7) return false;
  const uint32_t s0 = static_cast<uint32_t>(w0 >> 32u);
  const uint32_t s7 = static_cast<uint32_t>(w7 >> 32u);
  if (s0 != s7 || s0 == kSentinelFirst) return false;
  const uint32_t status = static_cast<uint32_t>(w1 >> 32u);
  if (((status >> kRecordMicLsb) & 3u) != 0u) fail("MIC error reported in sequencer record");
  return (status & bit) != 0u;
}

}  // namespace

int main(int argc, char** argv) {
  std::string xclbin, bdf, kernel, instance;
  fs::path kit_dir;
  uint64_t end_timeout_ms = 10000ull;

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
    else if (flag == "--end-timeout-ms") end_timeout_ms = std::stoull(next());
    else if (flag == "-h" || flag == "--help") {
      std::cout << "Usage: t_accel_fi --xclbin <file> --kit <dir> "
                   "[--device-bdf <bdf>] [--kernel <name>] [--instance <name>] "
                   "[--end-timeout-ms MS]\n";
      return 0;
    } else {
      std::cerr << "ERROR unknown flag " << flag << "\n";
      return 2;
    }
  }
  if (xclbin.empty() || kit_dir.empty()) {
    std::cerr << "ERROR need --xclbin and --kit\n";
    return 2;
  }

  try {
    FiKit kit = load_fi_kit(kit_dir);
    if (kernel.empty() || instance.empty()) {
      const auto discovered = discover_kernel_instance(xclbin);
      if (kernel.empty()) kernel = discovered.first;
      if (instance.empty()) instance = discovered.second;
    }

    xrt::device device = bdf.empty() ? xrt::device(0) : xrt::device(bdf);
    const xrt::uuid uuid = device.load_xclbin(xclbin);
    xrt::ip ip(device, uuid, kernel + ":{" + instance + "}");
    auto rd = [&](uint32_t addr) { return ip.read_register(addr); };
    auto wr = [&](uint32_t addr, uint32_t val) { ip.write_register(addr, val); };

    if (rd(kRegEngineStateId) != kEngineStateIdExpect)
      fail("unexpected KRNL_ENGINE_STATE_ID");
    if (rd(kRegSeqId) != kSeqIdExpected)
      fail("unexpected SEQ_ID");
    const uint32_t st0 = rd(kRegSeqStatus);
    if (rd(kRegSeqErr) != 0 || (st0 & (1u << kStatusHaltedBit)) ||
        (st0 & 0x77u) != 0 || !(st0 & (1u << kStatusQuiescentBit)))
      fail("command sequencer is not idle and clean");
    if (rd(kRegSeqWdog) == 0) fail("SEQ_WDOG is 0");

    // DDR buffer (4 KiB aligned inside a slightly larger BO).
    const int ddr_group = arg_memory_group(xclbin, instance, "memory_m01", false, 1);
    xrt::bo ddr_backing(device, kit.ddr_bytes + 4096, ddr_group);
    const uint64_t ddr_shift = (uint64_t{0} - ddr_backing.address()) & 0xfffu;
    xrt::bo ddr(ddr_backing, kit.ddr_bytes, ddr_shift);
    const uint64_t ddr_base = ddr.address();
    const uint32_t ddr_window = static_cast<uint32_t>(ddr_base >> kDramWindowShift);
    if (static_cast<uint32_t>((ddr_base + kit.ddr_bytes - 1) >> kDramWindowShift) != ddr_window)
      fail("DDR buffer crosses a 128 GiB window");

    wr(kRegDramBaseHi, ddr_window);
    if (rd(kRegDramBaseHi) != ddr_window) fail("failed to program MIC_DRAM_BASE");

    auto* ddr_host = ddr.map<unsigned char*>();
    std::memset(ddr_host, 0, kit.ddr_bytes);
    if (!kit.ddr_image.empty())
      std::memcpy(ddr_host, kit.ddr_image.data(), kit.ddr_image.size());
    ddr.sync(XCL_BO_SYNC_BO_TO_DEVICE);

    // Run MMIO preamble (XDA LUT setup) while sequencer is disabled.
    for (const auto& op : kit.preamble) {
      if (!op.poll) {
        wr(op.addr, op.value);
      } else {
        const auto deadline = Clock::now() + std::chrono::milliseconds(1000);
        while ((rd(op.addr) & op.mask) != op.value) {
          if (Clock::now() > deadline) fail("preamble poll timed out");
        }
      }
    }

    // Relocate preload and stream ring programs.
    patch_relocs(kit.preload.words, kit.preload.relocs, ddr_base);
    patch_relocs(kit.ring_s0.words, kit.ring_s0.relocs, ddr_base);
    patch_relocs(kit.ring_s1.words, kit.ring_s1.relocs, ddr_base);

    // HOST[0] window: records, ring0, ring1, call0 (reused for preload then S0), call1 (S1).
    const uint64_t ring_bytes = align4k(uint64_t{kRingEntries} * 8u);
    const uint64_t ring1_offset = kRing0Offset + ring_bytes;
    const uint64_t call0_offset = ring1_offset + ring_bytes;
    const uint64_t pre_body_words = kit.preload.words.size() > 1 ? kit.preload.words.size() - 1 : 0;
    const uint64_t body0_words = kit.ring_s0.words.size() - 1;
    const uint64_t body1_words = kit.ring_s1.words.size() - 1;
    const uint64_t call0_stride = align64(std::max(pre_body_words, body0_words) * 8u);
    const uint64_t call1_offset = call0_offset + call0_stride;
    const uint64_t call1_stride = align64(body1_words * 8u);
    const uint64_t window_bytes = align4k(call1_offset + call1_stride);

    const int host_group = arg_memory_group(xclbin, instance, "memory_host", true, 7);
    xrt::bo window(device, window_bytes, xrt::bo::flags::host_only, host_group);
    auto* win = window.map<unsigned char*>();
    std::memset(win, 0, window_bytes);
    const uint64_t win_base = window.address();
    if (win_base & 0xfffu) fail("host window is not 4 KiB aligned");

    // Configure shared window & S0 ring.
    wr(kRegSeqWinBaseLo, static_cast<uint32_t>(win_base));
    wr(kRegSeqWinBaseHi, static_cast<uint32_t>(win_base >> 32u));
    wr(kRegSeqWinSize, static_cast<uint32_t>(window_bytes));
    const uint64_t ring0_addr = win_base + kRing0Offset;
    const uint64_t rec0_addr = win_base + kRecord0Offset;
    wr(kRegSeqS0RingBaseLo, static_cast<uint32_t>(ring0_addr));
    wr(kRegSeqS0RingBaseHi, static_cast<uint32_t>(ring0_addr >> 32u));
    wr(kRegSeqS0RingSize, kRingEntries);
    wr(kRegSeqS0NotifyLo, static_cast<uint32_t>(rec0_addr));
    wr(kRegSeqS0NotifyHi, static_cast<uint32_t>(rec0_addr >> 32u));

    auto* ring0 = reinterpret_cast<uint64_t*>(win + kRing0Offset);
    auto* ring1 = reinterpret_cast<uint64_t*>(win + ring1_offset);
    auto* call0 = reinterpret_cast<uint64_t*>(win + call0_offset);
    auto* call1 = reinterpret_cast<uint64_t*>(win + call1_offset);
    auto* rec0 = reinterpret_cast<volatile uint64_t*>(win + kRecord0Offset);
    auto* rec1 = reinterpret_cast<volatile uint64_t*>(win + kRecord1Offset);

    struct SeqGuard {
      xrt::ip& kernel_ip;
      bool armed = false;
      void arm(uint32_t mask) {
        kernel_ip.write_register(kRegSeqCtrl, mask);
        armed = true;
      }
      void disarm() {
        if (!armed) return;
        kernel_ip.write_register(kRegSeqCtrl, 0u);
        armed = false;
      }
      ~SeqGuard() {
        try { disarm(); } catch (...) {}
      }
    } seq_guard{ip};

    auto wait_quiescent = [&] {
      const auto deadline = Clock::now() + std::chrono::milliseconds(end_timeout_ms);
      while ((rd(kRegSeqStatus) & (1u << kStatusQuiescentBit)) == 0u) {
        if (Clock::now() > deadline) fail("sequencer did not reach quiescent state");
      }
    };

    uint32_t tail0 = rd(kRegSeqS0RingHead);
    uint32_t tail1 = 0;

    // One-time preload into on-chip SRAM on S0.
    if (pre_body_words > 0) {
      wr(kRegSeqOwner, kSeqOwner1Stream);
      wr(kRegKrnlStatus, kGrAllMask);
      seq_guard.arm(1u);
      if (rd(kRegSeqErr) != 0) fail("preload: stream 0 failed to enable");
      std::memcpy(call0, kit.preload.words.data(), pre_body_words * 8u);
      arm_record(rec0);
      ring0[tail0 % kRingEntries] = seq_word(
          kOpCall, static_cast<uint32_t>(pre_body_words & 0xffu),
          static_cast<uint32_t>(pre_body_words >> 8u),
          static_cast<uint32_t>(call0_offset / 8u));
      ring0[(tail0 + 1u) % kRingEntries] = kit.preload.words.back();
      std::atomic_thread_fence(std::memory_order_seq_cst);
      window.sync(XCL_BO_SYNC_BO_TO_DEVICE);
      const auto deadline = Clock::now() + std::chrono::milliseconds(end_timeout_ms);
      tail0 += 2u;
      wr(kRegSeqS0RingTail, tail0);
      while (!record_landed(rec0, kRecordEndBit)) {
        if (Clock::now() > deadline)
          fail("preload timed out (seq_err=" + std::to_string(rd(kRegSeqErr)) + ")");
      }
      seq_guard.disarm();
      wait_quiescent();
    }

    // Configure 2-stream execution (S0 || S1).
    const uint32_t owner = kit.owner_s0 | (kit.owner_s1 << 16u);
    wr(kRegSeqOwner, owner);
    const uint64_t ring1_addr = win_base + ring1_offset;
    const uint64_t rec1_addr = win_base + kRecord1Offset;
    wr(kRegSeqS1RingBaseLo, static_cast<uint32_t>(ring1_addr));
    wr(kRegSeqS1RingBaseHi, static_cast<uint32_t>(ring1_addr >> 32u));
    wr(kRegSeqS1RingSize, kRingEntries);
    wr(kRegSeqS1NotifyLo, static_cast<uint32_t>(rec1_addr));
    wr(kRegSeqS1NotifyHi, static_cast<uint32_t>(rec1_addr >> 32u));
    if (rd(kRegSeqErr) != 0) fail("sequencer rejected 2-stream configuration");
    tail0 = rd(kRegSeqS0RingHead);
    tail1 = rd(kRegSeqS1RingHead);
    wr(kRegKrnlStatus, kGrAllMask);
    seq_guard.arm(3u);
    if (rd(kRegSeqErr) != 0) fail("sequencer streams failed to start");

    // Copy immutable S0/S1 frame CALL bodies once.
    std::memcpy(call0, kit.ring_s0.words.data(), body0_words * 8u);
    std::memcpy(call1, kit.ring_s1.words.data(), body1_words * 8u);
    const uint64_t s0_call = seq_word(
        kOpCall, static_cast<uint32_t>(body0_words & 0xffu),
        static_cast<uint32_t>(body0_words >> 8u),
        static_cast<uint32_t>(call0_offset / 8u));
    const uint64_t s1_call = seq_word(
        kOpCall, static_cast<uint32_t>(body1_words & 0xffu),
        static_cast<uint32_t>(body1_words >> 8u),
        static_cast<uint32_t>(call1_offset / 8u));
    const uint64_t s0_end = kit.ring_s0.words.back();
    const uint64_t s1_end = kit.ring_s1.words.back();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    window.sync(XCL_BO_SYNC_BO_TO_DEVICE);

    const bool conv0_h3tap = (kit.conv0_layout == "h3tap");
    const int H = kit.height, W = kit.width;

    std::cout << "READY" << std::endl;

    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.empty()) continue;
      std::istringstream iss(line);
      std::string cmd;
      iss >> cmd;
      if (cmd == "WRITE") {
        std::string name, path;
        if (!(iss >> name >> path)) fail("WRITE requires <name> <path>");
        auto it = kit.inputs.find(name);
        if (it == kit.inputs.end()) fail("unknown input tensor: " + name);
        const auto data = read_bytes(path);
        const bool is_h3tap = conv0_h3tap && (name == "coarse.conv0" || name == "refine.conv0");
        int rows = H / 2, cols = W / 2;
        if (name == "coarse.conv0") { rows = H / 4; cols = W / 4; }
        uint64_t min_off = kit.ddr_bytes, max_end = 0;
        if (is_h3tap) {
          const size_t line_bytes = size_t(cols | 1) * kSurfaceBytes;
          if (data.size() != size_t(rows + 2) * line_bytes)
            fail("h3tap input size mismatch for " + name);
          for (const Region& b : it->second) {
            const size_t want = size_t(b.y1 - b.y0 + 2) * line_bytes;
            if (b.bytes != want || b.y1 > uint64_t(rows))
              fail("h3tap band mismatch for " + name);
            std::memcpy(ddr_host + b.offset, data.data() + size_t(b.y0) * line_bytes, want);
            min_off = std::min(min_off, b.offset);
            max_end = std::max(max_end, b.offset + b.bytes);
          }
        } else {
          const size_t line_bytes = size_t(cols) * kSurfaceBytes;
          const size_t full_surfaces = data.size() / (size_t(rows) * line_bytes);
          if (full_surfaces == 0 || data.size() != full_surfaces * size_t(rows) * line_bytes)
            fail("surface input size mismatch for " + name);
          for (const Region& b : it->second) {
            const size_t band_rows = size_t(b.y1 - b.y0);
            const size_t surf_bytes = band_rows * line_bytes;
            if (surf_bytes == 0 || (b.bytes % surf_bytes) != 0 || b.y1 > uint64_t(rows))
              fail("surface band mismatch for " + name);
            const size_t band_surfaces = size_t(b.bytes / surf_bytes);
            if (band_surfaces < full_surfaces) fail("band smaller than input tensor");
            for (size_t s = 0; s < full_surfaces; ++s) {
              std::memcpy(ddr_host + b.offset + s * surf_bytes,
                          data.data() + (s * size_t(rows) + size_t(b.y0)) * line_bytes,
                          surf_bytes);
            }
            for (size_t s = full_surfaces; s < band_surfaces; ++s) {
              std::memset(ddr_host + b.offset + s * surf_bytes, 0, surf_bytes);
            }
            min_off = std::min(min_off, b.offset);
            max_end = std::max(max_end, b.offset + b.bytes);
          }
        }
        if (max_end > min_off) {
          const uint64_t sync_off = min_off & ~uint64_t{0xfffu};
          const uint64_t sync_end = std::min(align4k(max_end), kit.ddr_bytes);
          ddr.sync(XCL_BO_SYNC_BO_TO_DEVICE, sync_end - sync_off, sync_off);
        }
        std::cout << "OK" << std::endl;
      } else if (cmd == "RUN") {
        arm_record(rec0);
        arm_record(rec1);
        ring0[tail0 % kRingEntries] = s0_call;
        ring0[(tail0 + 1u) % kRingEntries] = s0_end;
        ring1[tail1 % kRingEntries] = s1_call;
        ring1[(tail1 + 1u) % kRingEntries] = s1_end;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        window.sync(XCL_BO_SYNC_BO_TO_DEVICE, call0_offset, 0);
        const auto t0 = Clock::now();
        tail1 += 2u;
        wr(kRegSeqS1RingTail, tail1);
        tail0 += 2u;
        wr(kRegSeqS0RingTail, tail0);
        bool end0 = false, end1 = false;
        const auto deadline = t0 + std::chrono::milliseconds(end_timeout_ms);
        while (!(end0 && end1)) {
          if (!end0 && record_landed(rec0, kRecordEndBit)) end0 = true;
          if (!end1 && record_landed(rec1, kRecordNotifyBit)) end1 = true;
          if (Clock::now() > deadline) {
            std::ostringstream err;
            err << "timeout end0=" << int(end0) << " end1=" << int(end1)
                << " seq_err=0x" << std::hex << rd(kRegSeqErr)
                << " err_info=0x" << rd(kRegSeqErrInfo)
                << " err_pc=" << std::dec << rd(kRegSeqErrPc)
                << " eng=0x" << std::hex << rd(kRegEngineState)
                << " eng_hi=0x" << rd(kRegEngineStateHi)
                << " gr=0x" << rd(kRegKrnlStatus);
            fail(err.str());
          }
        }
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        std::cout << "OK " << ms << std::endl;
      } else if (cmd == "READ") {
        std::string name, path;
        if (!(iss >> name >> path)) fail("READ requires <name> <path>");
        auto it = kit.outputs.find(name);
        if (it == kit.outputs.end()) fail("unknown output tensor: " + name);
        size_t total_elems = 0;
        bool by_rows = false;
        size_t row_elems = 0;
        if (name == "fused_8") {
          total_elems = size_t(2) * size_t(H / 8) * size_t(W / 8) * size_t(kit.dim_8);
        } else if (name == "fused_16") {
          total_elems = size_t(2) * size_t(H / 16) * size_t(W / 16) * size_t(kit.dim_16);
        } else if (name == "coarse.head") {
          by_rows = true;
          row_elems = size_t(W / 4) * kHeadLanes;
          total_elems = size_t(H / 4) * row_elems;
        } else if (name == "refine.head") {
          by_rows = true;
          row_elems = size_t(W / 2) * kHeadLanes;
          total_elems = size_t(H / 2) * row_elems;
        } else {
          fail("unsupported output tensor: " + name);
        }
        uint64_t min_off = kit.ddr_bytes, max_end = 0;
        for (const Region& r : it->second) {
          min_off = std::min(min_off, r.offset);
          max_end = std::max(max_end, r.offset + r.bytes);
        }
        if (max_end > min_off) {
          const uint64_t sync_off = min_off & ~uint64_t{0xfffu};
          const uint64_t sync_end = std::min(align4k(max_end), kit.ddr_bytes);
          ddr.sync(XCL_BO_SYNC_BO_FROM_DEVICE, sync_end - sync_off, sync_off);
        }
        std::vector<unsigned char> buf(total_elems * 2u, 0);
        size_t copied = 0;
        for (const Region& r : it->second) {
          const size_t first_elem = by_rows ? size_t(r.y0) * row_elems : size_t(r.element0);
          if (first_elem * 2u + r.bytes > buf.size())
            fail("output region exceeds tensor size for " + name);
          std::memcpy(buf.data() + first_elem * 2u, ddr_host + r.offset, r.bytes);
          copied += r.bytes;
        }
        if (copied != buf.size()) fail("output regions do not cover tensor " + name);
        write_bytes(path, buf.data(), buf.size());
        std::cout << "OK" << std::endl;
      } else if (cmd == "QUIT") {
        seq_guard.disarm();
        wait_quiescent();
        std::cout << "OK" << std::endl;
        break;
      } else {
        fail("unknown command: " + cmd);
      }
    }
    return 0;
  } catch (const std::exception& e) {
    std::cout << "ERROR " << e.what() << std::endl;
    std::cerr << "T_ACCEL_FI_FAIL reason=" << e.what() << "\n";
    return 1;
  }
}

#include "core/index.h"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <type_traits>

#include "core/pinyin.h"

#ifdef KYSEARCH_HAVE_RE2
#include <re2/re2.h>
#endif

namespace kysearch {

namespace {

constexpr size_t kNumGrams = 65536;

inline char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

inline std::string to_lower(std::string s) {
  for (auto& c : s) c = ascii_lower(c);
  return s;
}

inline bool is_ascii_str(std::string_view s) {
  for (char c : s)
    if ((unsigned char)c >= 0x80) return false;
  return true;
}

inline bool is_word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

bool contains(std::string_view hay, std::string_view needle, bool whole_word) {
  if (needle.empty()) return true;
  size_t pos = 0;
  while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
    if (!whole_word) return true;
    bool left_ok = pos == 0 || !is_word_char(hay[pos - 1]);
    size_t right = pos + needle.size();
    bool right_ok = right >= hay.size() || !is_word_char(hay[right]);
    if (left_ok && right_ok) return true;
    ++pos;
  }
  return false;
}

inline u32 gram_key(unsigned char a, unsigned char b) { return u32(a) << 8 | b; }

u32 append_arena(std::vector<char>& arena, std::string_view s) {
  u32 off = (u32)arena.size();
  arena.insert(arena.end(), s.begin(), s.end());
  return off;
}

std::string_view last_component(std::string_view path) {
  size_t p = path.find_last_of('/');
  return p == std::string_view::npos ? path : path.substr(p + 1);
}

// 零分配的大小写不敏感包含（needle 需已小写）
bool contains_ci(std::string_view hay, std::string_view needle_lower,
                 bool whole_word) {
  const size_t n = needle_lower.size();
  if (n == 0) return true;
  if (hay.size() < n) return false;
  for (size_t pos = 0; pos + n <= hay.size(); ++pos) {
    size_t k = 0;
    while (k < n && ascii_lower(hay[pos + k]) == needle_lower[k]) ++k;
    if (k < n) continue;
    if (!whole_word) return true;
    bool lok = pos == 0 || !is_word_char(hay[pos - 1]);
    size_t r = pos + n;
    bool rok = r >= hay.size() || !is_word_char(hay[r]);
    if (lok && rok) return true;
  }
  return false;
}

bool starts_with(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() &&
         s.compare(0, prefix.size(), prefix) == 0;
}

inline bool has_wildcard(std::string_view s) {
  return s.find('*') != std::string_view::npos ||
         s.find('?') != std::string_view::npos;
}

inline size_t utf8_char_len(unsigned char b) {
  if (b < 0x80) return 1;
  if (b >= 0xF0) return 4;
  if (b >= 0xE0) return 3;
  if (b >= 0xC0) return 2;
  return 1;
}

// 线性时间迭代通配符匹配（* 匹配任意串，? 匹配单个 UTF-8 字符，无指数回溯）
bool glob_match(std::string_view pat, std::string_view text, bool ci) {
  size_t pi = 0, ti = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  while (ti < text.size()) {
    if (pi < pat.size() && pat[pi] == '*') {
      star_p = pi++;
      star_t = ti;
    } else if (pi < pat.size() && pat[pi] == '?') {
      size_t step = utf8_char_len((unsigned char)text[ti]);
      if (ti + step > text.size()) step = 1;
      ++pi;
      ti += step;
    } else if (pi < pat.size() &&
               (ci ? ascii_lower(pat[pi]) == ascii_lower(text[ti])
                   : pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1;
      size_t step = utf8_char_len((unsigned char)text[star_t]);
      if (star_t + step > text.size()) step = 1;
      star_t += step;
      ti = star_t;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') ++pi;
  return pi == pat.size();
}

std::string_view longest_literal_segment(std::string_view pat) {
  std::string_view best;
  size_t i = 0;
  while (i < pat.size()) {
    while (i < pat.size() && (pat[i] == '*' || pat[i] == '?')) ++i;
    size_t start = i;
    while (i < pat.size() && pat[i] != '*' && pat[i] != '?') ++i;
    if (i - start > best.size()) best = pat.substr(start, i - start);
  }
  return best;
}

void collect_pos_terms(const QNode& n, std::vector<int>& out) {
  switch (n.kind) {
    case QNode::Term:
      if (n.term >= 0) out.push_back(n.term);
      break;
    case QNode::And:
    case QNode::Or:
      for (const auto& k : n.kids) collect_pos_terms(k, out);
      break;
    case QNode::Not:
      break;
  }
}

bool flags_eq(const QueryFlags& a, const QueryFlags& b) {
  return a.case_sensitive == b.case_sensitive && a.whole_word == b.whole_word &&
         a.match_path == b.match_path && a.regex == b.regex;
}
bool filters_eq(const Filters& a, const Filters& b) {
  return a.has_ext == b.has_ext && a.exts == b.exts &&
         a.size_cmp == b.size_cmp && a.size_bytes == b.size_bytes &&
         a.has_dm == b.has_dm && a.dm_from == b.dm_from && a.dm_to == b.dm_to &&
         a.type_filter == b.type_filter && a.has_path_sub == b.has_path_sub &&
         a.path_sub == b.path_sub;
}

size_t next_pow2(size_t n) {
  size_t p = 64;
  while (p < n) p <<= 1;
  return p;
}

// ---- 过滤器值解析（同 v2）----

bool parse_size_value(const std::string& s, u64& bytes) {
  char* end = nullptr;
  double v = std::strtod(s.c_str(), &end);
  if (end == s.c_str() || v < 0) return false;
  std::string unit = to_lower(std::string(end));
  double mul = 1;
  if (unit.empty() || unit == "b") mul = 1;
  else if (unit == "kb" || unit == "k") mul = 1024;
  else if (unit == "mb" || unit == "m") mul = 1024 * 1024;
  else if (unit == "gb" || unit == "g") mul = 1024.0 * 1024 * 1024;
  else if (unit == "tb" || unit == "t") mul = 1024.0 * 1024 * 1024 * 1024;
  else return false;
  bytes = (u64)(v * mul);
  return true;
}

bool parse_day(const std::string& s, std::int64_t& sec) {
  int y, m, d;
  if (std::sscanf(s.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return false;
  if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) return false;
  std::tm tmv{};
  tmv.tm_year = y - 1900;
  tmv.tm_mon = m - 1;
  tmv.tm_mday = d;
  tmv.tm_isdst = -1;
  time_t t = std::mktime(&tmv);
  if (t == (time_t)-1) return false;
  sec = (std::int64_t)t;
  return true;
}

std::tm local_now() {
  time_t t = std::time(nullptr);
  std::tm tmv{};
  localtime_r(&t, &tmv);
  return tmv;
}

time_t tm_to_time(std::tm tmv) {
  tmv.tm_hour = 0;
  tmv.tm_min = 0;
  tmv.tm_sec = 0;
  tmv.tm_isdst = -1;
  return std::mktime(&tmv);
}

bool parse_dm_value(const std::string& v, std::int64_t& from, std::int64_t& to) {
  std::string s = to_lower(v);
  std::tm n = local_now();
  if (s == "today") { from = tm_to_time(n); to = from + 86400; return true; }
  if (s == "yesterday") { n.tm_mday -= 1; from = tm_to_time(n); to = from + 86400; return true; }
  if (s == "thisweek") {
    int dsm = (n.tm_wday + 6) % 7;
    n.tm_mday -= dsm;
    from = tm_to_time(n);
    to = from + 7 * 86400;
    return true;
  }
  if (s == "thismonth") {
    n.tm_mday = 1;
    from = tm_to_time(n);
    std::tm nx = n;
    nx.tm_mon += 1;
    to = tm_to_time(nx);
    return true;
  }
  if (s.size() >= 2 && s.back() == 'd' &&
      s.find_first_not_of("0123456789", 0) == s.size() - 1) {
    int days = std::atoi(s.c_str());
    if (days <= 0) return false;
    to = std::time(nullptr) + 86400;
    from = to - (std::int64_t)days * 86400;
    return true;
  }
  size_t dots = s.find("..");
  if (dots != std::string::npos) {
    std::int64_t a, b;
    if (!parse_day(v.substr(0, dots), a) || !parse_day(v.substr(dots + 2), b))
      return false;
    from = a;
    to = b + 86400;
    return true;
  }
  if (parse_day(v, from)) { to = from + 86400; return true; }
  return false;
}

bool is_date_token(const std::string& v) {
  return v.find('-') != std::string::npos ||
         (!v.empty() && v.back() == 'd' &&
          v.find_first_not_of("0123456789") == v.size() - 1) ||
         to_lower(v) == "today" || to_lower(v) == "yesterday" ||
         to_lower(v) == "thisweek" || to_lower(v) == "thismonth";
}

// ---- 布尔词法 + 递归下降 ----

enum TokType { T_LP, T_RP, T_OR, T_NOT, T_WORD };
struct Tok {
  TokType t;
  std::string s;
};

void classify_word(const std::string& w, Query& q, std::vector<Tok>& toks) {
  size_t colon = w.find(':');
  if (colon == std::string::npos) {
    toks.push_back(Tok{T_WORD, w});
    return;
  }
  std::string key = to_lower(w.substr(0, colon));
  std::string val = w.substr(colon + 1);
  if (key == "ext" && !val.empty()) {
    q.filt.has_ext = true;
    std::string v = to_lower(val);
    if (!v.empty() && v[0] == '.') v = v.substr(1);
    size_t start = 0;
    while (start <= v.size()) {
      size_t comma = v.find(',', start);
      std::string one = v.substr(start, comma == std::string::npos
                                             ? std::string::npos
                                             : comma - start);
      if (!one.empty()) q.filt.exts.push_back(one);
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
  } else if (key == "size" && !val.empty()) {
    const char* p = val.c_str();
    int cmp = 5;
    if (*p == '>' || *p == '<') {
      cmp = (*p == '>') ? 1 : 3;
      ++p;
      if (*p == '=') { cmp = (cmp == 1) ? 2 : 4; ++p; }
    } else if (*p == '=') {
      ++p;
    }
    if (parse_size_value(p, q.filt.size_bytes)) q.filt.size_cmp = cmp;
  } else if (key == "dm" && !val.empty() && is_date_token(val)) {
    std::int64_t f, t;
    if (parse_dm_value(val, f, t)) {
      q.filt.has_dm = true;
      q.filt.dm_from = f;
      q.filt.dm_to = t;
    }
  } else if (key == "type" &&
             (to_lower(val) == "file" || to_lower(val) == "dir")) {
    q.filt.type_filter = to_lower(val) == "file" ? 1 : 2;
  } else if (key == "folder" || key == "dir") {
    q.filt.type_filter = 2;
    if (!val.empty()) toks.push_back(Tok{T_WORD, val});
  } else if (key == "file") {
    q.filt.type_filter = 1;
    if (!val.empty()) toks.push_back(Tok{T_WORD, val});
  } else if (key == "path" && !val.empty()) {
    q.filt.has_path_sub = true;
    q.filt.path_sub = to_lower(val);
  } else if (key == "content" && !val.empty()) {
    q.content_terms.push_back(val);
  } else {
    toks.push_back(Tok{T_WORD, w});  // 冒号词当普通关键词
  }
}

struct Parser {
  const std::vector<Tok>& toks;
  size_t pos = 0;
  Query& q;
  bool ok = true;
  int depth = 0;  // 嵌套深度守卫（恶意多括号防栈溢出）

  bool peek_is(TokType t) const { return pos < toks.size() && toks[pos].t == t; }

  QNode parse_expr() {
    QNode left = parse_and();
    if (!peek_is(T_OR)) return left;
    QNode node;
    node.kind = QNode::Or;
    node.kids.push_back(std::move(left));
    while (peek_is(T_OR)) {
      ++pos;
      node.kids.push_back(parse_and());
    }
    return node;
  }

  QNode parse_and() {
    std::vector<QNode> ks;
    while (peek_is(T_LP) || peek_is(T_NOT) || peek_is(T_WORD)) {
      if (ks.size() >= 16) { ok = false; break; }  // 防深防炸
      ks.push_back(parse_unary());
    }
    if (ks.empty()) { ok = false; return QNode{}; }
    if (ks.size() == 1) return std::move(ks[0]);
    QNode n;
    n.kind = QNode::And;
    n.kids = std::move(ks);
    return n;
  }

  QNode parse_unary() {
    struct DepthGuard {
      int& d;
      explicit DepthGuard(int& x) : d(++x) {}
      ~DepthGuard() { --d; }
    } dg(depth);
    if (depth > 64) {
      ok = false;
      return QNode{};
    }
    if (peek_is(T_NOT)) {
      ++pos;
      if (pos >= toks.size()) {  // 尾随 '!'：词法合法但无操作数
        ok = false;
        return QNode{};
      }
      QNode n;
      n.kind = QNode::Not;
      n.kids.push_back(parse_unary());
      return n;
    }
    if (peek_is(T_LP)) {
      ++pos;
      QNode e = parse_expr();
      if (peek_is(T_RP)) ++pos;
      else ok = false;
      return e;
    }
    if (pos >= toks.size()) {  // 容错：不应到达
      ok = false;
      return QNode{};
    }
    // T_WORD
    QNode n;
    n.kind = QNode::Term;
    n.term = (int)q.terms.size();
    q.terms.push_back(toks[pos].s);
    ++pos;
    return n;
  }
};

}  // namespace

Query parse_query(const std::string& raw, QueryFlags flags) {
  Query q;
  q.raw = raw;
  q.flags = flags;

  std::vector<Tok> toks;
  std::string cur;
  auto flush = [&] {
    if (!cur.empty()) {
      classify_word(cur, q, toks);
      cur.clear();
    }
  };
  for (char c : raw) {
    switch (c) {
      case ' ': case '\t': case '\n': case '\r': flush(); break;
      case '(': flush(); toks.push_back(Tok{T_LP, ""}); break;
      case ')': flush(); toks.push_back(Tok{T_RP, ""}); break;
      case '|': flush(); toks.push_back(Tok{T_OR, ""}); break;
      case '!': flush(); toks.push_back(Tok{T_NOT, ""}); break;
      default: cur.push_back(c);
    }
  }
  flush();

  Parser p{toks, 0, q, true};
  if (!toks.empty()) q.root = p.parse_expr();
  // 容错：多余符号丢弃，解析失败退化为 AND 全词
  if (!p.ok) {
    q.root = QNode{};
    q.terms.clear();
    for (const auto& t : toks)
      if (t.t == T_WORD) q.terms.push_back(t.s);
    if (!q.terms.empty()) {
      q.root.kind = QNode::And;
      for (size_t i = 0; i < q.terms.size(); ++i)
        q.root.kids.push_back(QNode{QNode::Term, (int)i, {}});
    }
  }

  // 全正词 AND（快速路径 + 增量缓存适用）
  q.flat_and = !q.terms.empty() && q.root.kind == QNode::And &&
               q.root.kids.size() == q.terms.size();
  if (q.flat_and)
    for (const auto& k : q.root.kids)
      if (k.kind != QNode::Term) q.flat_and = false;
  return q;
}

// ---- FileIndex ----

u32 FileIndex::hash_exact32(std::string_view opath) {
  u64 h = 14695981039346656037ull;  // FNV-1a 64
  for (char c : opath) {
    h ^= (unsigned char)c;
    h *= 1099511628211ull;
  }
  return (u32)(h ^ (h >> 32));
}

std::string_view FileIndex::name(u32 i) const {
  const Entry& e = entries_[i];
  return {name_arena_.data() + e.name_off, e.name_len};
}

std::string_view FileIndex::lname(u32 i) const {
  const Entry& e = entries_[i];
  if (e.flags & kFlagLowerSame)
    return {name_arena_.data() + e.name_off, e.name_len};
  return {lname_arena_.data() + e.lname_off, e.lname_len};
}

std::string_view FileIndex::pname(u32 i) const {
  const Entry& e = entries_[i];
  return {pname_arena_.data() + e.pname_off, e.pname_len};
}

std::string FileIndex::build_path(u32 i) const {
  if (i >= entries_.size()) return {};
  constexpr size_t kStackCap = 128;
  std::string_view stack_parts[kStackCap];
  std::vector<std::string_view> heap_parts;
  size_t depth = 0;
  u32 cur = i;
  std::string_view prefix;
  size_t guard = entries_.size() + 1;
  while (cur != kNone && guard--) {
    if (cur & kPrefixFlag) {
      u32 pi = cur & ~kPrefixFlag;
      if (pi < parent_prefixes_.size()) prefix = parent_prefixes_[pi];
      break;
    }
    if (cur >= entries_.size()) break;
    const Entry& e = entries_[cur];
    std::string_view nm{name_arena_.data() + e.name_off, e.name_len};
    if (depth < kStackCap) stack_parts[depth++] = nm;
    else heap_parts.push_back(nm);
    cur = e.parent_id;
  }
  size_t total = prefix.size();
  for (size_t k = 0; k < depth; ++k) total += 1 + stack_parts[k].size();
  for (auto sv : heap_parts) total += 1 + sv.size();
  std::string out;
  out.reserve(total);
  if (!prefix.empty()) out.append(prefix.data(), prefix.size());
  for (size_t k = heap_parts.size(); k > 0; --k) {
    if (!out.empty() && out.back() != '/') out.push_back('/');
    auto sv = heap_parts[k - 1];
    out.append(sv.data(), sv.size());
  }
  for (size_t k = depth; k > 0; --k) {
    if (!out.empty() && out.back() != '/') out.push_back('/');
    auto sv = stack_parts[k - 1];
    out.append(sv.data(), sv.size());
  }
  return out;
}

bool FileIndex::path_equals(u32 idx, std::string_view target) const {
  u32 cur = idx;
  size_t guard = entries_.size() + 1;
  while (cur != kNone && guard--) {
    if (cur >= entries_.size()) return false;
    const Entry& e = entries_[cur];
    std::string_view nm{name_arena_.data() + e.name_off, e.name_len};
    if (target.size() < nm.size() ||
        target.compare(target.size() - nm.size(), nm.size(), nm) != 0)
      return false;
    target.remove_suffix(nm.size());
    if (e.parent_id == kNone) return target.empty();
    if (e.parent_id & kPrefixFlag) {
      u32 pi = e.parent_id & ~kPrefixFlag;
      if (pi >= parent_prefixes_.size()) return false;
      std::string_view pfx = parent_prefixes_[pi];
      if (pfx.empty()) return target.empty();
      if (pfx == "/") return target == "/";
      if (target.size() != pfx.size() + 1 || target.back() != '/') return false;
      target.remove_suffix(1);
      return target == pfx;
    }
    if (target.empty() || target.back() != '/') return false;
    target.remove_suffix(1);
    cur = e.parent_id;
  }
  return false;
}

void FileIndex::path_table_rehash(size_t new_cap) {
  new_cap = next_pow2(new_cap);
  std::vector<PathSlot> next(new_cap);
  const size_t mask = new_cap - 1;
  size_t cnt = 0;
  for (const auto& s : by_path_) {
    if (s.idx == kNone || dead_[s.idx]) continue;
    size_t pos = (size_t)(s.hash32 & mask);
    while (next[pos].idx != kNone) pos = (pos + 1) & mask;
    next[pos] = s;
    ++cnt;
  }
  by_path_.swap(next);
  by_path_count_ = cnt;
}

void FileIndex::path_table_insert(u32 h32, u32 idx) {
  if (by_path_.empty() || (by_path_count_ + 1) * 10 >= by_path_.size() * 7) {
    path_table_rehash(by_path_.empty() ? 64 : by_path_.size() * 2);
  }
  const size_t mask = by_path_.size() - 1;
  size_t pos = (size_t)(h32 & mask);
  while (by_path_[pos].idx != kNone) pos = (pos + 1) & mask;
  by_path_[pos] = PathSlot{h32, idx};
  ++by_path_count_;
}

u32 FileIndex::path_table_find(u32 h32, std::string_view target) const {
  if (by_path_.empty()) return kNone;
  const size_t mask = by_path_.size() - 1;
  size_t pos = (size_t)(h32 & mask);
  while (by_path_[pos].idx != kNone) {
    u32 cand = by_path_[pos].idx;
    if (by_path_[pos].hash32 == h32 && !dead_[cand] &&
        path_equals(cand, target))
      return cand;
    pos = (pos + 1) & mask;
  }
  return kNone;
}

u32 FileIndex::relock_intern_prefix(std::string_view pfx) {
  std::string key(pfx);
  auto it = prefix_map_.find(key);
  if (it != prefix_map_.end()) return it->second;
  u32 id = (u32)parent_prefixes_.size();
  parent_prefixes_.push_back(key);
  prefix_map_.emplace(std::move(key), id);
  return id;
}

u32 FileIndex::add(std::string_view lname, std::string_view opath,
                   std::string_view pname, u64 size, std::int64_t mtime,
                   EntryType type) {
  std::unique_lock<std::shared_mutex> g(mtx_);
  return relock_add(lname, opath, pname, size, mtime, type);
}

u32 FileIndex::relock_add(std::string_view lname, std::string_view opath,
                          std::string_view pname, u64 size,
                          std::int64_t mtime, EntryType type) {
  std::string_view parent_str;
  std::string_view base_name;
  size_t slash = opath.find_last_of('/');
  if (slash == std::string_view::npos) {
    base_name = opath;
  } else if (slash == 0) {
    parent_str = "/";
    base_name = opath.substr(1);
  } else {
    parent_str = opath.substr(0, slash);
    base_name = opath.substr(slash + 1);
  }

  Entry e;
  if (!parent_str.empty()) {
    u32 pid = path_table_find(hash_exact32(parent_str), parent_str);
    if (pid != kNone) {
      e.parent_id = pid;
    } else {
      e.parent_id = kPrefixFlag | relock_intern_prefix(parent_str);
    }
  } else {
    e.parent_id = kPrefixFlag | relock_intern_prefix("");
  }

  e.name_off = append_arena(name_arena_, base_name);
  e.name_len = (u32)base_name.size();
  if (lname == base_name) {
    e.flags |= kFlagLowerSame;
    e.lname_off = 0;
    e.lname_len = 0;
  } else {
    e.lname_off = append_arena(lname_arena_, lname);
    e.lname_len = (u32)lname.size();
  }
  e.pname_off = append_arena(pname_arena_, pname);
  e.pname_len = (u32)pname.size();
  e.size = size;
  e.mtime_sec = mtime;
  e.type = type;
  entries_.push_back(e);
  dead_.push_back(0);
  rank_.push_back(kNone);  // 与条目数同步（order_valid_ 已为 false）
  u32 idx = (u32)(entries_.size() - 1);
  path_table_insert(hash_exact32(opath), idx);
  if (finalized_) {
    relock_append_overflow(idx);
    relock_link_parent(idx);
    order_valid_ = false;  // rank 未覆盖新条目
    ++pending_updates_;
    std::lock_guard<std::mutex> cg(cache_mtx_);
    cache_.valid = false;
  }
  return idx;
}

// 已持锁：新条目的 gram 写入溢出区（finalize 时并入扁平主结构）
void FileIndex::relock_append_overflow(u32 idx) {
  auto insert = [&](std::string_view s) {
    for (size_t j = 0; j + 1 < s.size(); ++j) {
      if (j > 0 && s[j] == s[j - 1] && s[j + 1] == s[j]) continue;
      auto& v = gram_overflow_[gram_key((unsigned char)s[j],
                                        (unsigned char)s[j + 1])];
      if (v.empty() || v.back() != idx) v.push_back(idx);  // 集合语义
    }
  };
  insert(lname(idx));
  if (entry(idx).pname_len) insert(pname(idx));
}

// 已持锁：把条目挂到父目录的子树列表（路径模式用）
void FileIndex::relock_link_parent(u32 idx) {
  u32 pid = entries_[idx].parent_id;
  if (pid == kNone || (pid & kPrefixFlag)) return;
  if (pid < entries_.size() && !dead_[pid]) {
    dir_children_[pid].push_back(idx);
  }
}

const u32* FileIndex::gram_find(u32 key, size_t& n) const {
  if (key >= kNumGrams || gram_off_.size() != kNumGrams + 1) {
    n = 0;
    return nullptr;
  }
  u64 a = gram_off_[key];
  u64 b = gram_off_[key + 1];
  n = (size_t)(b - a);
  return n ? gram_data_.data() + a : nullptr;
}

void FileIndex::finalize() {
  std::unique_lock<std::shared_mutex> g(mtx_);

  // 0) 解析多线程序列化阶段落入 parent_prefixes_ 的中间父目录，并压缩前缀表
  for (u32 i = 0; i < entries_.size(); ++i) {
    u32 pid = entries_[i].parent_id;
    if (pid != kNone && (pid & kPrefixFlag)) {
      u32 pi = pid & ~kPrefixFlag;
      if (pi < parent_prefixes_.size() && !parent_prefixes_[pi].empty()) {
        const std::string& pstr = parent_prefixes_[pi];
        u32 found = path_table_find(hash_exact32(pstr), pstr);
        if (found != kNone && found != i) {
          entries_[i].parent_id = found;
        }
      }
    }
  }
  {
    std::vector<std::string> compact_pfx;
    std::unordered_map<std::string, u32> compact_map;
    for (u32 i = 0; i < entries_.size(); ++i) {
      u32 pid = entries_[i].parent_id;
      if (pid != kNone && (pid & kPrefixFlag)) {
        u32 old_pi = pid & ~kPrefixFlag;
        if (old_pi < parent_prefixes_.size()) {
          const std::string& pstr = parent_prefixes_[old_pi];
          auto it = compact_map.find(pstr);
          u32 new_pi;
          if (it != compact_map.end()) {
            new_pi = it->second;
          } else {
            new_pi = (u32)compact_pfx.size();
            compact_pfx.push_back(pstr);
            compact_map.emplace(pstr, new_pi);
          }
          entries_[i].parent_id = kPrefixFlag | new_pi;
        }
      }
    }
    parent_prefixes_.swap(compact_pfx);
    prefix_map_.swap(compact_map);
  }

  // 1) 两趟 CSR 扁平倒排重建（零 unordered_map 临时桶，峰值额外内存 < 1MB）
  std::vector<u64> counts(kNumGrams, 0);
  std::vector<u32> seen(kNumGrams, kNone);
  size_t alive_n = 0;
  for (u32 i = 0; i < entries_.size(); ++i) {
    if (dead_[i]) continue;
    ++alive_n;
    auto count_str = [&](std::string_view s) {
      for (size_t j = 0; j + 1 < s.size(); ++j) {
        u32 key = gram_key((unsigned char)s[j], (unsigned char)s[j + 1]);
        if (seen[key] != i) {
          seen[key] = i;
          ++counts[key];
        }
      }
    };
    count_str(lname(i));
    if (entries_[i].pname_len) count_str(pname(i));
  }

  gram_off_.assign(kNumGrams + 1, 0);
  u64 total = 0;
  for (size_t k = 0; k < kNumGrams; ++k) {
    gram_off_[k] = total;
    total += counts[k];
    counts[k] = gram_off_[k];  // 复用 counts 作为 Pass 2 写游标
  }
  gram_off_[kNumGrams] = total;

  gram_data_.resize((size_t)total);
  std::fill(seen.begin(), seen.end(), kNone);
  for (u32 i = 0; i < entries_.size(); ++i) {
    if (dead_[i]) continue;
    auto emit_str = [&](std::string_view s) {
      for (size_t j = 0; j + 1 < s.size(); ++j) {
        u32 key = gram_key((unsigned char)s[j], (unsigned char)s[j + 1]);
        if (seen[key] != i) {
          seen[key] = i;
          gram_data_[(size_t)counts[key]++] = i;
        }
      }
    };
    emit_str(lname(i));
    if (entries_[i].pname_len) emit_str(pname(i));
  }
  gram_overflow_.clear();

  // 2) rank（名序整数化）
  std::vector<u32> order;
  order.reserve(alive_n);
  for (u32 i = 0; i < entries_.size(); ++i)
    if (!dead_[i]) order.push_back(i);
  auto by_name = [this](u32 a, u32 b) {
    auto na = lname(a), nb = lname(b);
    if (na != nb) return na < nb;
    return build_path(a) < build_path(b);
  };
  std::sort(order.begin(), order.end(), by_name);
  rank_.assign(entries_.size(), kNone);
  for (size_t pos = 0; pos < order.size(); ++pos) rank_[order[pos]] = (u32)pos;
  order_valid_ = true;

  // 3) 清理路径哈希表中的死槽并重建目录子树索引
  if (alive_n > 0) {
    path_table_rehash(next_pow2(alive_n * 2));
  } else {
    by_path_.clear();
    by_path_count_ = 0;
  }
  dir_children_.clear();
  for (u32 i = 0; i < entries_.size(); ++i) {
    if (dead_[i]) continue;
    u32 pid = entries_[i].parent_id;
    if (pid != kNone && !(pid & kPrefixFlag) && pid < entries_.size()) {
      if (dead_[pid]) {
        std::string pp = build_path(pid);
        u32 alive_pid = path_table_find(hash_exact32(pp), pp);
        if (alive_pid != kNone) {
          entries_[i].parent_id = alive_pid;
          pid = alive_pid;
        }
      }
      if (!dead_[pid]) dir_children_[pid].push_back(i);
    }
  }

  pending_updates_ = 0;
  finalized_ = true;
  std::lock_guard<std::mutex> cg(cache_mtx_);
  cache_.valid = false;
}

void FileIndex::clear() {
  std::unique_lock<std::shared_mutex> g(mtx_);
  std::lock_guard<std::mutex> cg(cache_mtx_);
  name_arena_.clear(); lname_arena_.clear(); pname_arena_.clear();
  parent_prefixes_.clear(); prefix_map_.clear();
  entries_.clear(); dead_.clear();
  by_path_.clear(); by_path_count_ = 0;
  gram_off_.clear(); gram_data_.clear();
  gram_overflow_.clear(); dir_children_.clear(); rank_.clear();
  finalized_ = false; order_valid_ = false; pending_updates_ = 0;
  cache_.valid = false;
}

void FileIndex::swap(FileIndex& o) {
  if (this == &o) return;
  // std::lock 死锁避免：并发 A.swap(B)/B.swap(A) 时两把锁一次性获取
  std::unique_lock<std::shared_mutex> g1(mtx_, std::defer_lock);
  std::unique_lock<std::shared_mutex> g2(o.mtx_, std::defer_lock);
  std::lock(g1, g2);
  name_arena_.swap(o.name_arena_);
  lname_arena_.swap(o.lname_arena_);
  pname_arena_.swap(o.pname_arena_);
  parent_prefixes_.swap(o.parent_prefixes_);
  prefix_map_.swap(o.prefix_map_);
  entries_.swap(o.entries_);
  dead_.swap(o.dead_);
  by_path_.swap(o.by_path_);
  std::swap(by_path_count_, o.by_path_count_);
  gram_off_.swap(o.gram_off_);
  gram_data_.swap(o.gram_data_);
  gram_overflow_.swap(o.gram_overflow_);
  dir_children_.swap(o.dir_children_);
  rank_.swap(o.rank_);
  std::swap(finalized_, o.finalized_);
  std::swap(order_valid_, o.order_valid_);
  std::swap(pending_updates_, o.pending_updates_);
  std::swap(roots_, o.roots_);
  std::lock_guard<std::mutex> c1(cache_mtx_);
  std::lock_guard<std::mutex> c2(o.cache_mtx_);
  cache_.valid = false;
  o.cache_.valid = false;
}

size_t FileIndex::entry_count() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  return entries_.size();
}
size_t FileIndex::alive_count() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  size_t n = 0;
  for (u32 i = 0; i < entries_.size(); ++i) n += dead_[i] ? 0 : 1;
  return n;
}
bool FileIndex::finalized() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  return finalized_;
}

u32 FileIndex::find_by_path(const std::string& opath) const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  return path_table_find(hash_exact32(opath), opath);
}

bool FileIndex::remove_by_path(const std::string& opath) {
  std::unique_lock<std::shared_mutex> g(mtx_);
  u32 idx = path_table_find(hash_exact32(opath), opath);
  if (idx == kNone) return false;
  dead_[idx] = 1;
  ++pending_updates_;
  std::lock_guard<std::mutex> cg(cache_mtx_);
  cache_.valid = false;
  return true;
}

u32 FileIndex::upsert(const std::string& opath, u64 size, std::int64_t mtime,
                      EntryType type, const std::string& pname) {
  std::string ln = to_lower(std::string(last_component(opath)));
  // 标记旧条目 dead 与追加新条目在同一把写锁内完成（原两段式存在
  // TOCTOU：并发 upsert 同路径可产生重复存活条目/瞬时"消失"）
  std::unique_lock<std::shared_mutex> g(mtx_);
  u32 old_idx = path_table_find(hash_exact32(opath), opath);
  if (old_idx != kNone) dead_[old_idx] = 1;
  u32 new_idx = relock_add(ln, opath, pname, size, mtime, type);
  if (old_idx != kNone && finalized_) {
    auto it = dir_children_.find(old_idx);
    if (it != dir_children_.end()) {
      auto children = std::move(it->second);
      dir_children_.erase(it);
      for (u32 c : children) {
        if (c < entries_.size()) entries_[c].parent_id = new_idx;
      }
      dir_children_[new_idx] = std::move(children);
    }
  }
  return new_idx;
}

bool FileIndex::snapshot_row(u32 i, u64& size, std::int64_t& mtime,
                             EntryType& type, std::string& opath) const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  if (i >= entries_.size()) return false;
  const Entry& e = entries_[i];
  size = e.size;
  mtime = e.mtime_sec;
  type = (EntryType)e.type;
  opath = build_path(i);
  return true;
}

bool FileIndex::alive(u32 i) const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  return i < entries_.size() && !dead_[i];
}

size_t FileIndex::pending_updates() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  return pending_updates_;
}

size_t FileIndex::remove_by_path_prefix(const std::string& opath_prefix) {
  std::unique_lock<std::shared_mutex> g(mtx_);
  std::string p = opath_prefix;
  if (p.empty()) return 0;
  if (p.back() != '/') p += '/';
  size_t n = 0;
  for (u32 i = 0; i < entries_.size(); ++i) {
    if (dead_[i]) continue;
    if (starts_with(build_path(i), p)) {
      dead_[i] = 1;
      ++n;
    }
  }
  if (n) {
    pending_updates_ += n;
    std::lock_guard<std::mutex> cg(cache_mtx_);
    cache_.valid = false;
  }
  return n;
}

void FileIndex::set_roots(const std::vector<std::string>& roots) {
  std::unique_lock<std::shared_mutex> g(mtx_);
  roots_.clear();
  roots_.reserve(roots.size());
  for (const auto& r : roots) roots_.push_back(to_lower(r));
}

std::vector<std::string> FileIndex::roots() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  return roots_;
}

std::vector<std::string> FileIndex::all_dir_paths() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  std::vector<std::string> out;
  for (u32 i = 0; i < entries_.size(); ++i)
    if (!dead_[i] && entries_[i].type == EntryType::Dir)
      out.push_back(build_path(i));
  return out;
}

IndexStats FileIndex::stats() const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  IndexStats s;
  s.entry_count = entries_.size();
  s.lname_bytes = lname_arena_.size();
  s.opath_bytes = name_arena_.size();
  for (const auto& p : parent_prefixes_) s.opath_bytes += p.size();
  s.pname_bytes = pname_arena_.size();
  if (gram_off_.size() == kNumGrams + 1) {
    for (size_t k = 0; k < kNumGrams; ++k)
      if (gram_off_[k + 1] > gram_off_[k]) ++s.gram_keys;
  }
  s.gram_postings = gram_data_.size();
  for (const auto& kv : gram_overflow_) s.gram_overflow += kv.second.size();
  for (u32 i = 0; i < entries_.size(); ++i) s.alive_count += dead_[i] ? 0 : 1;
  s.order_valid = order_valid_;
  return s;
}

bool FileIndex::pass_filters(u32 i, const Query& q) const {
  const Filters& f = q.filt;
  const Entry& e = entries_[i];
  if (f.type_filter) {
    bool is_file = e.type == EntryType::File;
    if (f.type_filter == 1 && !is_file) return false;
    if (f.type_filter == 2 && is_file) return false;
  }
  if (f.has_ext) {
    std::string_view n = lname(i);
    size_t dot = n.find_last_of('.');
    std::string_view ext = dot == std::string_view::npos ? std::string_view{}
                                                         : n.substr(dot + 1);
    bool ok = false;
    for (const auto& want : f.exts)
      if (ext == want) { ok = true; break; }
    if (!ok) return false;
  }
  if (f.size_cmp) {
    switch (f.size_cmp) {
      case 1: if (!(e.size > f.size_bytes)) return false; break;
      case 2: if (!(e.size >= f.size_bytes)) return false; break;
      case 3: if (!(e.size < f.size_bytes)) return false; break;
      case 4: if (!(e.size <= f.size_bytes)) return false; break;
      default: if (e.size != f.size_bytes) return false; break;
    }
  }
  if (f.has_dm && !(e.mtime_sec >= f.dm_from && e.mtime_sec < f.dm_to))
    return false;
  if (f.has_path_sub && !contains_ci(build_path(i), f.path_sub, false))
    return false;
  return true;
}

// 单词条完整匹配（含通配符/大小写/全字/路径模式/拼音模糊归一化；供 Term 求值与缓存过滤）
bool FileIndex::term_match(u32 i, const std::string& term, const Query& q) const {
  if (!q.flags.regex && has_wildcard(term)) {
    if (q.flags.match_path) {
      std::string full = build_path(i);
      return glob_match(term, full, !q.flags.case_sensitive);
    }
    return q.flags.case_sensitive
               ? glob_match(term, name(i), false)
               : glob_match(to_lower(term), lname(i), false);
  }
  std::string low = to_lower(term);
  bool hit;
  if (q.flags.match_path) {
    hit = contains_ci(build_path(i), low, q.flags.whole_word);
  } else {
    hit = contains(lname(i), low, q.flags.whole_word);
    if (!hit && !q.flags.case_sensitive && !q.flags.whole_word &&
        entry(i).pname_len) {
      std::string norm = is_ascii_str(low) ? pinyin_normalize(low) : low;
      hit = contains(pname(i), norm, false);
    }
  }
  if (hit && q.flags.case_sensitive) {
    if (q.flags.match_path) {
      std::string full = build_path(i);
      hit = contains(full, term, q.flags.whole_word);
    } else {
      hit = contains(name(i), term, q.flags.whole_word);
    }
  }
  return hit;
}

void FileIndex::collect_subtree(u32 dir, std::vector<u32>& out) const {
  std::vector<u32> stack{dir};
  while (!stack.empty()) {
    u32 d = stack.back();
    stack.pop_back();
    out.push_back(d);
    auto it = dir_children_.find(d);
    if (it == dir_children_.end()) continue;
    for (u32 c : it->second) {
      if (dead_[c]) continue;
      if (entries_[c].type == EntryType::Dir) stack.push_back(c);
      else out.push_back(c);
    }
  }
}

void FileIndex::gram_scan(std::string_view needle, const std::string& term,
                          const Query& q, std::vector<u32>& out) const {
  // 选最小驱动 gram（扁平区 + 溢出区），任一 gram 全缺席即无匹配
  const u32* best = nullptr;
  size_t best_n = 0;
  const std::vector<u32>* best_ov = nullptr;
  for (size_t j = 0; j + 1 < needle.size(); ++j) {
    u32 key = gram_key((unsigned char)needle[j], (unsigned char)needle[j + 1]);
    size_t n = 0;
    const u32* span = gram_find(key, n);
    const std::vector<u32>* ov = nullptr;
    auto oit = gram_overflow_.find(key);
    if (oit != gram_overflow_.end()) ov = &oit->second;
    size_t total = n + (ov ? ov->size() : 0);
    if (total == 0) return;
    if (!best || total < best_n + (best_ov ? best_ov->size() : 0)) {
      best = span;
      best_n = n;
      best_ov = ov;
    }
  }
  size_t a = 0, b = 0;
  while ((best && a < best_n) || (best_ov && b < best_ov->size())) {
    u32 i;
    if (best && a < best_n &&
        (!best_ov || b >= best_ov->size() || best[a] <= (*best_ov)[b]))
      i = best[a++];
    else
      i = (*best_ov)[b++];
    if (!out.empty() && out.back() == i) continue;
    if (!dead_[i] && term_match(i, term, q)) out.push_back(i);
  }
}

void FileIndex::term_candidates(const Query& q, size_t term_idx,
                                std::vector<u32>& out) const {
  const std::string& term = q.terms[term_idx];
  const std::string low = to_lower(term);

  // ---- 通配符模式（* / ?）：抽最长非通配子串走 2-gram 倒排加速 ----
  if (!q.flags.regex && has_wildcard(term)) {
    if (!q.flags.match_path) {
      std::string_view seg = longest_literal_segment(low);
      if (seg.size() >= 2) {
        gram_scan(seg, term, q, out);
        return;
      }
    }
    for (u32 i = 0; i < entries_.size(); ++i)
      if (!dead_[i] && term_match(i, term, q)) out.push_back(i);
    return;
  }

  // 大小写敏感：在原始文本上验证（lower 候选必为超集）
  auto cs_filter = [&](std::vector<u32>& v) {
    if (!q.flags.case_sensitive) return;
    std::vector<u32> kept;
    kept.reserve(v.size());
    for (u32 i : v) {
      bool ok = q.flags.match_path
                    ? contains(build_path(i), term, q.flags.whole_word)
                    : contains(name(i), term, q.flags.whole_word);
      if (ok) kept.push_back(i);
    }
    v = std::move(kept);
  };

  // ---- 路径模式 ----
  if (q.flags.match_path) {
    // 跨段词（含 '/'，如 assets/icons）与全字模式：线性扫保全语义
    if (low.find('/') != std::string::npos || q.flags.whole_word) {
      for (u32 i = 0; i < entries_.size(); ++i)
        if (!dead_[i] && contains_ci(build_path(i), low, q.flags.whole_word))
          out.push_back(i);
      cs_filter(out);
      return;
    }
    // 词命中扫描根前缀（根之上的目录不入索引）：全集命中
    for (const auto& root : roots_) {
      if (contains(root, low, false)) {
        for (u32 i = 0; i < entries_.size(); ++i)
          if (!dead_[i]) out.push_back(i);
        cs_filter(out);
        return;
      }
    }
    // 单段词：自身名包含 ∪ 命中目录的整棵子树
    for (u32 i = 0; i < entries_.size(); ++i) {  // 目录名线性（目录 ~ n/10）
      if (dead_[i] || entries_[i].type != EntryType::Dir) continue;
      if (contains(lname(i), low, false)) collect_subtree(i, out);
    }
    for (u32 i = 0; i < entries_.size(); ++i)  // 自身名包含
      if (!dead_[i] && contains(lname(i), low, false)) out.push_back(i);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    cs_filter(out);
    return;
  }

  // ---- 名模式：gram 驱动（含拼音模糊归一化双路合并）----
  bool use_pinyin = !q.flags.case_sensitive && !q.flags.whole_word &&
                    is_ascii_str(low);
  std::string norm = use_pinyin ? pinyin_normalize(low) : low;
  if (low.size() < 2 || (use_pinyin && norm.size() < 2)) {
    for (u32 i = 0; i < entries_.size(); ++i)
      if (!dead_[i] && term_match(i, term, q)) out.push_back(i);
    return;
  }
  if (!use_pinyin || norm == low) {
    gram_scan(low, term, q, out);
    return;
  }
  std::vector<u32> c1, c2;
  gram_scan(low, term, q, c1);
  gram_scan(norm, term, q, c2);
  out.reserve(c1.size() + c2.size());
  size_t a = 0, b = 0;
  while (a < c1.size() && b < c2.size()) {
    if (c1[a] == c2[b]) { out.push_back(c1[a]); ++a; ++b; }
    else if (c1[a] < c2[b]) out.push_back(c1[a++]);
    else out.push_back(c2[b++]);
  }
  while (a < c1.size()) out.push_back(c1[a++]);
  while (b < c2.size()) out.push_back(c2[b++]);
}

void FileIndex::eval_node(const QNode& n, const Query& q,
                          std::vector<u32>& out) const {
  out.clear();
  if (n.kind == QNode::Term) {
    term_candidates(q, (size_t)n.term, out);
    return;
  }
  if (n.kind == QNode::Not) {  // 顶层 NOT：谓词扫描全集取反
    for (u32 i = 0; i < entries_.size(); ++i)
      if (pred_node(n, q, i)) out.push_back(i);
    return;
  }
  if (n.kind == QNode::Or) {
    bool has_not = false;
    for (const auto& k : n.kids)
      if (k.kind == QNode::Not) has_not = true;
    if (has_not) {  // OR 含负词：谓词回退（少见）
      for (u32 i = 0; i < entries_.size(); ++i)
        if (!dead_[i] && pred_node(n, q, i)) out.push_back(i);
      return;
    }
    for (const auto& k : n.kids) {
      std::vector<u32> v;
      eval_node(k, q, v);
      out.insert(out.end(), v.begin(), v.end());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return;
  }
  // And：正词相交、负词做差
  bool first = true;
  for (const auto& k : n.kids) {
    if (k.kind == QNode::Not) {
      std::vector<u32> neg;
      eval_node(k.kids[0], q, neg);
      if (first) {
        for (u32 i = 0; i < entries_.size(); ++i)
          if (!dead_[i]) out.push_back(i);
        first = false;
      }
      std::vector<u32> kept;
      kept.reserve(out.size());
      size_t a = 0, b = 0;
      while (a < out.size() && b < neg.size()) {
        if (out[a] == neg[b]) { ++a; ++b; }
        else if (out[a] < neg[b]) kept.push_back(out[a++]);
        else ++b;
      }
      while (a < out.size()) kept.push_back(out[a++]);
      out = std::move(kept);
      continue;
    }
    std::vector<u32> v;
    eval_node(k, q, v);
    if (first) {
      out = std::move(v);
      first = false;
      continue;
    }
    std::vector<u32> nxt;
    nxt.reserve(out.size());
    size_t a = 0, b = 0;
    while (a < out.size() && b < v.size()) {
      if (out[a] == v[b]) { nxt.push_back(out[a]); ++a; ++b; }
      else if (out[a] < v[b]) ++a;
      else ++b;
    }
    out = std::move(nxt);
  }
  if (first) out.clear();
}

// 谓词回退（含 NOT 的 OR / 顶层 NOT 用）
bool FileIndex::pred_node(const QNode& n, const Query& q, u32 i) const {
  switch (n.kind) {
    case QNode::Term:
      return !dead_[i] && term_match(i, q.terms[(size_t)n.term], q);
    case QNode::And:
      for (const auto& k : n.kids)
        if (!pred_node(k, q, i)) return false;
      return !dead_[i];
    case QNode::Or:
      for (const auto& k : n.kids)
        if (pred_node(k, q, i)) return !dead_[i];
      return false;
    case QNode::Not:
      return !dead_[i] && !pred_node(n.kids[0], q, i);
  }
  return false;
}

int FileIndex::score_term(u32 i, const std::string& term, const Query& q) const {
  if (!q.flags.regex && has_wildcard(term)) {
    if (q.flags.case_sensitive ? glob_match(term, name(i), false)
                               : glob_match(to_lower(term), lname(i), false))
      return 60;
    return 10;
  }
  std::string low = to_lower(term);
  std::string_view nm = q.flags.case_sensitive ? name(i) : lname(i);
  std::string_view t = q.flags.case_sensitive ? std::string_view(term)
                                              : std::string_view(low);
  if (nm == t) return 100;
  if (starts_with(nm, t)) return 80;
  if (contains(nm, t, q.flags.whole_word)) return 60;
  if (!q.flags.case_sensitive && !q.flags.whole_word &&
      entries_[i].pname_len > 0) {
    std::string norm = is_ascii_str(low) ? pinyin_normalize(low) : low;
    std::string_view pn = pname(i);
    if (contains(pn, norm, false)) {
      // 区分全拼(40)与首字母(20)：多变体时较长变体为全拼，最短变体为首字母
      size_t min_len = SIZE_MAX, max_len = 0;
      size_t pos = 0;
      while (pos <= pn.size()) {
        size_t sep = pn.find('\x1f', pos);
        size_t len = (sep == std::string_view::npos) ? (pn.size() - pos)
                                                     : (sep - pos);
        if (len < min_len) min_len = len;
        if (len > max_len) max_len = len;
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
      }
      if (min_len == max_len) return 40;
      pos = 0;
      while (pos <= pn.size()) {
        size_t sep = pn.find('\x1f', pos);
        std::string_view var =
            (sep == std::string_view::npos) ? pn.substr(pos)
                                            : pn.substr(pos, sep - pos);
        if (var.size() > min_len && contains(var, norm, false)) return 40;
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
      }
      return 20;
    }
  }
  return 10;
}

void FileIndex::sort_results(std::vector<u32>& v, const Query* q) const {
  std::vector<int> pos_terms;
  if (q && !q->flags.regex && !q->terms.empty()) {
    collect_pos_terms(q->root, pos_terms);
  }
  if (!pos_terms.empty()) {
    std::vector<std::pair<int, u32>> scored;
    scored.reserve(v.size());
    for (u32 idx : v) {
      int sc = 0;
      for (int ti : pos_terms) sc += score_term(idx, q->terms[(size_t)ti], *q);
      scored.emplace_back(sc, idx);
    }
    if (order_valid_) {
      std::sort(scored.begin(), scored.end(),
                [this](const std::pair<int, u32>& a,
                       const std::pair<int, u32>& b) {
                  if (a.first != b.first) return a.first > b.first;
                  return rank_[a.second] < rank_[b.second];
                });
    } else {
      std::sort(scored.begin(), scored.end(),
                [this](const std::pair<int, u32>& a,
                       const std::pair<int, u32>& b) {
                  if (a.first != b.first) return a.first > b.first;
                  auto na = lname(a.second), nb = lname(b.second);
                  if (na != nb) return na < nb;
                  return build_path(a.second) < build_path(b.second);
                });
    }
    for (size_t k = 0; k < scored.size(); ++k) v[k] = scored[k].second;
    return;
  }
  if (order_valid_) {
    std::sort(v.begin(), v.end(),
              [this](u32 a, u32 b) { return rank_[a] < rank_[b]; });
    return;
  }
  auto cmp = [this](u32 a, u32 b) {
    auto na = lname(a), nb = lname(b);
    if (na != nb) return na < nb;
    return build_path(a) < build_path(b);
  };
  std::sort(v.begin(), v.end(), cmp);
}

void FileIndex::sort_entries(std::vector<u32>& v, SortCol col, bool asc) const {
  std::shared_lock<std::shared_mutex> g(mtx_);
  const size_t n = entries_.size();
  v.erase(std::remove_if(v.begin(), v.end(),
                         [n](u32 i) { return (size_t)i >= n; }),
          v.end());
  if (col == SortCol::Name && asc && order_valid_) {
    std::sort(v.begin(), v.end(),
              [this](u32 a, u32 b) { return rank_[a] < rank_[b]; });
    return;
  }
  auto less = [this, col](u32 a, u32 b) -> bool {
    switch (col) {
      case SortCol::Name: {
        auto na = lname(a), nb = lname(b);
        if (na != nb) return na < nb;
        return build_path(a) < build_path(b);
      }
      case SortCol::Path:
        return build_path(a) < build_path(b);
      case SortCol::Size: {
        u64 sa = entries_[a].size, sb = entries_[b].size;
        if (sa != sb) return sa < sb;
        auto na = lname(a), nb = lname(b);
        if (na != nb) return na < nb;
        return build_path(a) < build_path(b);
      }
      case SortCol::Mtime: {
        auto ma = entries_[a].mtime_sec, mb = entries_[b].mtime_sec;
        if (ma != mb) return ma < mb;
        auto na = lname(a), nb = lname(b);
        if (na != nb) return na < nb;
        return build_path(a) < build_path(b);
      }
      case SortCol::Type: {
        auto ta = static_cast<std::uint8_t>(entries_[a].type);
        auto tb = static_cast<std::uint8_t>(entries_[b].type);
        if (ta != tb) return ta < tb;
        auto na = lname(a), nb = lname(b);
        if (na != nb) return na < nb;
        return build_path(a) < build_path(b);
      }
    }
    return build_path(a) < build_path(b);
  };
  if (asc) {
    std::sort(v.begin(), v.end(), less);
  } else {
    std::sort(v.begin(), v.end(),
              [&](u32 a, u32 b) { return less(b, a); });
  }
}

void FileIndex::cache_reset() const {
  std::lock_guard<std::mutex> g(cache_mtx_);
  cache_.valid = false;
}

void FileIndex::search(const Query& q, std::vector<u32>& out) const {
  out.clear();
  std::shared_lock<std::shared_mutex> g(mtx_);
  if (!finalized_) return;

#ifdef KYSEARCH_HAVE_RE2
  if (q.flags.regex) {
    // 正则使用原始输入（含 (?i) 等内联标志），不被布尔词法拆散
    RE2 re(q.raw.empty() ? std::string(q.terms.empty() ? "" : q.terms[0])
                         : q.raw);
    if (!re.ok()) return;
    // 正则匹配原始大小写文本
    for (u32 i = 0; i < entries_.size(); ++i) {
      if (dead_[i]) continue;
      bool hit = q.flags.match_path
                     ? RE2::PartialMatch(build_path(i), re)
                     : RE2::PartialMatch(name(i), re);
      if (hit && pass_filters(i, q)) out.push_back(i);
    }
    sort_results(out);
    return;
  }
#endif

  // ---- 增量缓存：末词延伸时在上次结果上过滤（连续打字热路径） ----
  std::lock_guard<std::mutex> cguard(cache_mtx_);
  if (q.flat_and && cache_.valid && q.terms.size() == cache_.terms.size() &&
      flags_eq(q.flags, cache_.flags) && filters_eq(q.filt, cache_.filt)) {
    bool prefix_ok = true;
    for (size_t i = 0; i + 1 < q.terms.size(); ++i)
      if (q.terms[i] != cache_.terms[i]) { prefix_ok = false; break; }
    const std::string& old_last = cache_.terms.back();
    const std::string& new_last = q.terms.back();
    if (prefix_ok && !q.flags.whole_word && !old_last.empty() &&
        !has_wildcard(old_last) && !has_wildcard(new_last) &&
        new_last.size() > old_last.size() &&
        new_last.compare(0, old_last.size(), old_last) == 0) {
      std::vector<u32> refined;
      refined.reserve(cache_.results.size());
      for (u32 i : cache_.results)
        if (term_match(i, new_last, q)) refined.push_back(i);
      sort_results(refined, &q);
      cache_.terms.back() = new_last;
      cache_.results = refined;
      out = std::move(refined);
      return;
    }
  }

  std::vector<u32> base;
  if (q.terms.empty()) {
    for (u32 i = 0; i < entries_.size(); ++i)
      if (!dead_[i]) base.push_back(i);
  } else {
    eval_node(q.root, q, base);
  }
  std::vector<u32> filtered;
  filtered.reserve(base.size());
  for (u32 i : base)
    if (pass_filters(i, q)) filtered.push_back(i);
  sort_results(filtered, &q);

  if (q.flat_and) {
    cache_.valid = true;
    cache_.terms = q.terms;
    cache_.flags = q.flags;
    cache_.filt = q.filt;
    cache_.results = filtered;
  }
  out = std::move(filtered);
}

// ---- 快照 v5：parent_id 目录树 + 65536 定长 CSR 倒排 + rank；原子落盘 ----

namespace {

struct SnapHeader {
  char magic[4] = {'K', 'Y', 'S', '5'};
  u32 version = 5;
  u32 entry_count = 0;
  u32 prefix_count = 0;
  u64 name_size = 0, lname_size = 0, pname_size = 0;
  u64 entry_bytes = 0, dead_bytes = 0;
  u64 gram_off_count = 0;  // 0 或 65537
  u64 gram_data_count = 0;
  u64 rank_bytes = 0;
  u32 overflow_lists = 0;
  u64 overflow_postings = 0;
  u32 order_valid_flag = 0;  // rank 是否可信（upsert 后未重建则不可信）
  u64 roots_bytes = 0;       // 扫描根串（小写，\n 分隔）
  u64 prefixes_bytes = 0;    // parent_prefixes_ 序列化总字节（每项 u32 len + bytes）
};
static_assert(std::is_trivially_copyable_v<SnapHeader>, "");
static_assert(std::is_trivially_copyable_v<Entry>, "");

}  // namespace

bool FileIndex::save(const std::string& path) const {
  std::unique_lock<std::shared_mutex> g(mtx_);
  std::string tmp = path + ".tmp";
  std::FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = true;
  SnapHeader h;
  h.entry_count = (u32)entries_.size();
  h.prefix_count = (u32)parent_prefixes_.size();
  h.name_size = name_arena_.size();
  h.lname_size = lname_arena_.size();
  h.pname_size = pname_arena_.size();
  h.entry_bytes = entries_.size() * sizeof(Entry);
  h.dead_bytes = dead_.size();
  h.gram_off_count = gram_off_.size();
  h.gram_data_count = gram_data_.size();
  h.order_valid_flag = order_valid_ ? 1 : 0;
  h.rank_bytes = order_valid_ ? rank_.size() * sizeof(u32) : 0;
  std::string roots_blob;
  for (const auto& r : roots_) {
    roots_blob += r;
    roots_blob.push_back('\n');
  }
  h.roots_bytes = roots_blob.size();
  u64 pfx_bytes = 0;
  for (const auto& p : parent_prefixes_) pfx_bytes += sizeof(u32) + p.size();
  h.prefixes_bytes = pfx_bytes;
  for (const auto& kv : gram_overflow_) {
    if (!kv.second.empty()) {
      h.overflow_lists++;
      h.overflow_postings += kv.second.size();
    }
  }
  ok &= std::fwrite(&h, sizeof h, 1, f) == 1;
  auto wr = [&](const void* p, size_t n) {
    if (n) ok &= std::fwrite(p, 1, n, f) == n;
  };
  wr(name_arena_.data(), (size_t)h.name_size);
  wr(lname_arena_.data(), (size_t)h.lname_size);
  wr(pname_arena_.data(), (size_t)h.pname_size);
  wr(entries_.data(), (size_t)h.entry_bytes);
  wr(dead_.data(), (size_t)h.dead_bytes);
  wr(gram_off_.data(), (size_t)(h.gram_off_count * sizeof(u64)));
  wr(gram_data_.data(), (size_t)(h.gram_data_count * sizeof(u32)));
  if (h.rank_bytes) wr(rank_.data(), (size_t)h.rank_bytes);
  for (const auto& kv : gram_overflow_) {
    if (kv.second.empty()) continue;
    u32 key = kv.first;
    u32 cnt = (u32)kv.second.size();
    wr(&key, sizeof key);
    wr(&cnt, sizeof cnt);
    wr(kv.second.data(), (size_t)cnt * sizeof(u32));
  }
  wr(roots_blob.data(), (size_t)h.roots_bytes);
  for (const auto& p : parent_prefixes_) {
    u32 len = (u32)p.size();
    wr(&len, sizeof len);
    wr(p.data(), len);
  }
  ok &= std::fflush(f) == 0;
  if (ok) ok &= ::fsync(::fileno(f)) == 0;  // 崩溃安全
  std::fclose(f);
  if (!ok) {
    ::unlink(tmp.c_str());
    return false;
  }
  return ::rename(tmp.c_str(), path.c_str()) == 0;
}

bool FileIndex::load(const std::string& path, FileIndex& out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  SnapHeader h;
  bool ok = std::fread(&h, sizeof h, 1, f) == 1;
  if (!ok || h.magic[0] != 'K' || h.magic[1] != 'Y' || h.magic[2] != 'S' ||
      h.magic[3] != '5' || h.version != 5) {
    std::fclose(f);
    return false;
  }
  FileIndex idx;
  {
    auto checked_add = [](u64& acc, u64 n) {
      return n <= UINT64_MAX - acc && (acc += n, true);
    };
    u64 declared = sizeof(SnapHeader);
    const bool sums_ok =
        checked_add(declared, h.name_size) &&
        checked_add(declared, h.lname_size) &&
        checked_add(declared, h.pname_size) &&
        checked_add(declared, h.entry_bytes) &&
        checked_add(declared, h.dead_bytes) &&
        checked_add(declared, (h.gram_off_count >> 61) ? UINT64_MAX
                                                       : h.gram_off_count * 8) &&
        checked_add(declared, (h.gram_data_count >> 62) ? UINT64_MAX
                                                        : h.gram_data_count * 4) &&
        checked_add(declared, h.rank_bytes) &&
        checked_add(declared, h.roots_bytes) &&
        checked_add(declared, h.prefixes_bytes);
    std::fseek(f, 0, SEEK_END);
    const long fsize = std::ftell(f);
    std::fseek(f, (long)sizeof h, SEEK_SET);
    if (!sums_ok || fsize < 0 || declared > (u64)fsize ||
        h.entry_bytes != (u64)h.entry_count * sizeof(Entry) ||
        (h.rank_bytes % sizeof(u32) != 0) ||
        (h.rank_bytes != 0 &&
         h.rank_bytes != (u64)h.entry_count * sizeof(u32)) ||
        (h.entry_count > 0
             ? h.gram_off_count != kNumGrams + 1
             : (h.gram_off_count != 0 && h.gram_off_count != kNumGrams + 1)) ||
        (h.gram_data_count >> 62)) {
      std::fclose(f);
      return false;
    }
  }
  auto rd = [](std::vector<char>& v, u64 n, std::FILE* fp) {
    v.resize((size_t)n);
    return n == 0 || std::fread(v.data(), 1, (size_t)n, fp) == n;
  };
  ok &= rd(idx.name_arena_, h.name_size, f);
  ok &= rd(idx.lname_arena_, h.lname_size, f);
  ok &= rd(idx.pname_arena_, h.pname_size, f);
  idx.entries_.resize(h.entry_count);
  ok &= h.entry_bytes == 0 ||
        std::fread(idx.entries_.data(), 1, (size_t)h.entry_bytes, f) ==
            (size_t)h.entry_bytes;
  idx.dead_.resize((size_t)h.dead_bytes);
  ok &= h.dead_bytes == 0 ||
        std::fread(idx.dead_.data(), 1, (size_t)h.dead_bytes, f) ==
            (size_t)h.dead_bytes;
  idx.gram_off_.resize((size_t)h.gram_off_count);
  ok &= h.gram_off_count == 0 ||
        std::fread(idx.gram_off_.data(), sizeof(u64), (size_t)h.gram_off_count,
                   f) == (size_t)h.gram_off_count;
  idx.gram_data_.resize((size_t)h.gram_data_count);
  ok &= h.gram_data_count == 0 ||
        std::fread(idx.gram_data_.data(), 4, (size_t)h.gram_data_count, f) ==
            (size_t)h.gram_data_count;
  idx.rank_.resize(h.rank_bytes ? (size_t)(h.rank_bytes / sizeof(u32)) : 0);
  ok &= h.rank_bytes == 0 ||
        std::fread(idx.rank_.data(), 4, (size_t)(h.rank_bytes / sizeof(u32)),
                   f) == (size_t)(h.rank_bytes / sizeof(u32));
  for (u32 i = 0; ok && i < h.overflow_lists; ++i) {
    u32 key = 0, cnt = 0;
    ok &= std::fread(&key, 4, 1, f) == 1;
    ok &= std::fread(&cnt, 4, 1, f) == 1;
    if (!ok || cnt == 0) { ok = cnt != 0; break; }
    {
      long cur = std::ftell(f);
      std::fseek(f, 0, SEEK_END);
      long fend = std::ftell(f);
      std::fseek(f, cur, SEEK_SET);
      if (fend < 0 || cur < 0 || (u64)(fend - cur) < (u64)cnt * 4) {
        ok = false;
        break;
      }
    }
    std::vector<u32> v((size_t)cnt);
    ok &= std::fread(v.data(), 4, (size_t)cnt, f) == (size_t)cnt;
    idx.gram_overflow_.emplace(key, std::move(v));
  }
  if (ok && h.roots_bytes) {
    std::string blob((size_t)h.roots_bytes, '\0');
    ok = std::fread(blob.data(), 1, blob.size(), f) == blob.size();
    if (ok) {
      size_t start = 0;
      while (start < blob.size()) {
        size_t nl = blob.find('\n', start);
        std::string one = blob.substr(start, nl - start);
        if (!one.empty()) idx.roots_.push_back(one);
        if (nl == std::string::npos) break;
        start = nl + 1;
      }
    }
  }
  if (ok && h.prefix_count) {
    idx.parent_prefixes_.reserve(h.prefix_count);
    u64 consumed = 0;
    for (u32 i = 0; ok && i < h.prefix_count; ++i) {
      u32 len = 0;
      ok &= std::fread(&len, sizeof len, 1, f) == 1;
      consumed += sizeof len;
      if (!ok || consumed > h.prefixes_bytes || len > h.prefixes_bytes - consumed) {
        ok = false;
        break;
      }
      std::string s(len, '\0');
      if (len) ok &= std::fread(s.data(), 1, len, f) == len;
      consumed += len;
      if (ok) {
        idx.prefix_map_[s] = (u32)idx.parent_prefixes_.size();
        idx.parent_prefixes_.push_back(std::move(s));
      }
    }
  }
  std::fclose(f);
  if (!ok) return false;

  // 结构一致性校验
  auto validate = [&]() -> bool {
    if (!idx.gram_off_.empty() && idx.gram_off_.size() != kNumGrams + 1)
      return false;
    for (size_t k = 0; k < idx.gram_off_.size(); ++k) {
      if (idx.gram_off_[k] > (u64)idx.gram_data_.size()) return false;
      if (k && idx.gram_off_[k] < idx.gram_off_[k - 1]) return false;
    }
    for (u32 e : idx.gram_data_)
      if (e >= idx.entries_.size()) return false;
    for (const auto& kv : idx.gram_overflow_) {
      if (kv.first > 0xFFFF) return false;
      for (u32 e : kv.second)
        if (e >= idx.entries_.size()) return false;
    }
    for (u32 i = 0; i < idx.entries_.size(); ++i) {
      const Entry& e = idx.entries_[i];
      if ((u64)e.name_off + e.name_len > idx.name_arena_.size() ||
          (!(e.flags & kFlagLowerSame) &&
           (u64)e.lname_off + e.lname_len > idx.lname_arena_.size()) ||
          (u64)e.pname_off + e.pname_len > idx.pname_arena_.size())
        return false;
      if (e.parent_id != kNone) {
        if (e.parent_id & kPrefixFlag) {
          if ((e.parent_id & ~kPrefixFlag) >= idx.parent_prefixes_.size())
            return false;
        } else if (e.parent_id >= idx.entries_.size()) {
          return false;
        }
      }
    }
    return true;
  };
  if (!validate()) return false;
  if (idx.dead_.size() != idx.entries_.size())
    idx.dead_.assign(idx.entries_.size(), 0);
  if (idx.rank_.size() != idx.entries_.size())
    idx.rank_.assign(idx.entries_.size(), kNone);

  // 仅重建紧凑路径哈希表与目录树（O(n)，无 gram 重建、无排序）
  {
    std::unique_lock<std::shared_mutex> g2(idx.mtx_);
    size_t alive_n = 0;
    for (u32 i = 0; i < idx.entries_.size(); ++i)
      if (!idx.dead_[i]) ++alive_n;
    if (alive_n > 0) idx.path_table_rehash(next_pow2(alive_n * 2));
    for (u32 i = 0; i < idx.entries_.size(); ++i) {
      if (idx.dead_[i]) continue;
      std::string full = idx.build_path(i);
      idx.path_table_insert(hash_exact32(full), i);
    }
    for (u32 i = 0; i < idx.entries_.size(); ++i) {
      if (idx.dead_[i]) continue;
      u32 pid = idx.entries_[i].parent_id;
      if (pid != kNone && !(pid & kPrefixFlag) && pid < idx.entries_.size() &&
          idx.dead_[pid]) {
        std::string pp = idx.build_path(pid);
        u32 alive_pid = idx.path_table_find(hash_exact32(pp), pp);
        if (alive_pid != kNone) idx.entries_[i].parent_id = alive_pid;
      }
      idx.relock_link_parent(i);
    }
    idx.finalized_ = true;
    idx.order_valid_ = h.order_valid_flag == 1 &&
                       idx.rank_.size() == idx.entries_.size();
    if (!idx.order_valid_) idx.rank_.assign(idx.entries_.size(), kNone);
    idx.pending_updates_ = 0;
  }
  out.swap(idx);
  return true;
}

}  // namespace kysearch

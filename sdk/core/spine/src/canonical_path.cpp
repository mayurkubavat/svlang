/// @file
/// @brief Canonical slash-delimited `CanonicalPath` parser, normalizer, and glob matcher.
///
/// Invariant: normalizes dotted SV paths (`a.b.c`) and slash paths into `/a/b/c` with optional
/// `.prop` and `@domain`.

#include "sv/spine/canonical_path.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sv::spine {

namespace {

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::string_view HierarchyPortion(std::string_view path) noexcept {
  if (path == "/") {
    return path;
  }
  const size_t last_slash = path.rfind('/');
  if (last_slash == std::string_view::npos) {
    return path;
  }
  const size_t dot = path.find('.', last_slash + 1);
  if (dot == std::string_view::npos) {
    return path;
  }
  if (dot == 1 && last_slash == 0) {
    return "/";
  }
  return path.substr(0, dot);
}

void AppendSegments(std::string_view raw, char delim, std::vector<std::string_view>& out) {
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t next = raw.find(delim, pos);
    const std::string_view seg =
        (next == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, next - pos);
    if (!seg.empty() && seg != ".") {
      out.push_back(seg);
    }
    if (next == std::string_view::npos) {
      break;
    }
    pos = next + 1;
  }
}

}  // namespace

CanonicalPath CanonicalPath::Parse(std::string_view raw) {
  const std::string_view trimmed = TrimAscii(raw);
  if (trimmed.empty() || trimmed == "/" || trimmed == ".") {
    return Root();
  }

  // Normalize any Windows backslashes to forward slashes before splitting.
  std::string scratch;
  std::string_view input = trimmed;
  if (trimmed.find('\\') != std::string_view::npos) {
    scratch.assign(trimmed);
    std::ranges::replace(scratch, '\\', '/');
    input = scratch;
  }

  std::vector<std::string_view> segs;
  const bool has_slash = (input.find('/') != std::string_view::npos);
  if (has_slash) {
    AppendSegments(input, '/', segs);
  } else {
    AppendSegments(input, '.', segs);
  }

  if (segs.empty()) {
    return Root();
  }

  std::string out;
  out.reserve(input.size() + 2);
  for (const std::string_view seg : segs) {
    out.push_back('/');
    out.append(seg);
  }
  return CanonicalPath(std::move(out));
}

CanonicalPath CanonicalPath::JoinChild(std::string_view name) const {
  const std::string_view trimmed = TrimAscii(name);
  const std::string_view base = HierarchyPortion(path_);
  if (trimmed.empty() || trimmed == "/" || trimmed == ".") {
    return CanonicalPath(std::string(base));
  }

  CanonicalPath child = Parse(trimmed);
  if (child.IsRoot()) {
    return CanonicalPath(std::string(base));
  }
  if (base == "/") {
    return child;
  }

  std::string out;
  out.reserve(base.size() + child.Str().size());
  out.append(base);
  out.append(child.Str());
  return CanonicalPath(std::move(out));
}

CanonicalPath CanonicalPath::WithProperty(std::string_view prop) const {
  std::string_view p = TrimAscii(prop);
  while (!p.empty() && p.front() == '.') {
    p.remove_prefix(1);
  }
  const std::string_view base = HierarchyPortion(path_);
  if (p.empty()) {
    return CanonicalPath(std::string(base));
  }
  std::string out;
  out.reserve(base.size() + 1 + p.size());
  out.append(base);
  out.push_back('.');
  out.append(p);
  return CanonicalPath(std::move(out));
}

CanonicalPath CanonicalPath::WithDomain(std::string_view domain) const {
  std::string_view d = TrimAscii(domain);
  while (!d.empty() && d.front() == '@') {
    d.remove_prefix(1);
  }
  const std::string_view prop = PropertyName();
  const std::string_view base = HierarchyPortion(path_);

  // Strip any existing `@DOMAIN` on the leaf segment.
  const size_t last_slash = base.rfind('/');
  std::string_view stem = base;
  if (last_slash != std::string_view::npos) {
    const size_t at = base.find('@', last_slash + 1);
    if (at != std::string_view::npos) {
      stem = base.substr(0, at);
    }
  }

  std::string out;
  out.reserve(stem.size() + d.size() + prop.size() + 2);
  out.append(stem);
  if (!d.empty()) {
    out.push_back('@');
    out.append(d);
  }
  if (!prop.empty()) {
    out.push_back('.');
    out.append(prop);
  }
  if (out.empty()) {
    return Root();
  }
  return CanonicalPath(std::move(out));
}

CanonicalPath CanonicalPath::Parent() const {
  if (IsRoot()) {
    return Root();
  }
  const size_t last_slash = path_.rfind('/');
  if (last_slash == std::string::npos) {
    return Root();
  }
  // If this is a property path (`/a/b.prop`), its parent is the owning element (`/a/b`).
  const size_t dot = path_.find('.', last_slash + 1);
  if (dot != std::string::npos) {
    if (dot == 1 && last_slash == 0) {
      return Root();
    }
    return CanonicalPath(path_.substr(0, dot));
  }
  if (last_slash == 0) {
    return Root();
  }
  return CanonicalPath(path_.substr(0, last_slash));
}

std::string_view CanonicalPath::LeafName() const noexcept {
  if (IsRoot()) {
    return {};
  }
  const size_t last_slash = path_.rfind('/');
  if (last_slash == std::string::npos) {
    return path_;
  }
  const std::string_view tail = std::string_view(path_).substr(last_slash + 1);
  const size_t dot = tail.find('.');
  if (dot != std::string_view::npos) {
    return tail.substr(0, dot);
  }
  return tail;
}

std::string_view CanonicalPath::PropertyName() const noexcept {
  if (IsRoot()) {
    return {};
  }
  const size_t last_slash = path_.rfind('/');
  if (last_slash == std::string::npos) {
    return {};
  }
  const std::string_view tail = std::string_view(path_).substr(last_slash + 1);
  const size_t dot = tail.find('.');
  if (dot == std::string_view::npos) {
    return {};
  }
  return tail.substr(dot + 1);
}

std::string_view CanonicalPath::DomainName() const noexcept {
  const std::string_view leaf = LeafName();
  const size_t at = leaf.find('@');
  if (at == std::string_view::npos) {
    return {};
  }
  return leaf.substr(at + 1);
}

std::vector<std::string_view> CanonicalPath::Segments() const {
  std::vector<std::string_view> out;
  const std::string_view hier = HierarchyPortion(path_);
  if (hier == "/") {
    return out;
  }
  AppendSegments(hier, '/', out);
  return out;
}

bool CanonicalPath::MatchesGlob(std::string_view pattern) const {
  const size_t plen = pattern.size();
  const size_t slen = path_.size();
  const size_t stride = slen + 1;
  const size_t cells = (plen + 1) * stride;
  if (cells == 0) {
    return false;
  }
  std::vector<uint8_t> dp(cells, 0u);
  if (dp.empty()) {
    return false;
  }
  auto at = [&](size_t pi, size_t si) -> uint8_t& { return dp[(pi * stride) + si]; };

  at(0, 0) = 1u;
  for (size_t pi = 0; pi <= plen; ++pi) {
    for (size_t si = 0; si <= slen; ++si) {
      if (at(pi, si) == 0u || pi == plen) {
        continue;
      }

      // Special case: trailing `/**` matches either empty suffix at end-of-path or `/...`.
      if (pattern[pi] == '/' && pi + 3 == plen && pattern[pi + 1] == '*' &&
          pattern[pi + 2] == '*') {
        if (si == slen) {
          at(pi + 3, si) = 1u;
        }
        if (si < slen && path_[si] == '/') {
          at(pi + 1, si + 1) = 1u;
        }
        continue;
      }

      // Double-star `**`: crosses `/` boundaries.
      if (pattern[pi] == '*' && pi + 1 < plen && pattern[pi + 1] == '*') {
        const bool is_dir_glob =
            (pi + 2 < plen && pattern[pi + 2] == '/') && (pi == 0 || pattern[pi - 1] == '/');
        if (is_dir_glob) {
          // `**/` matches zero segments only at a segment boundary (`si == 0` or after `/`).
          if (si == 0 || path_[si - 1] == '/') {
            at(pi + 3, si) = 1u;
          }
          if (si < slen) {
            at(pi, si + 1) = 1u;
          }
        } else {
          at(pi + 2, si) = 1u;
          if (si < slen) {
            at(pi, si + 1) = 1u;
          }
        }
        continue;
      }

      // Single-star `*`: matches zero or more non-`/` characters within a single segment.
      if (pattern[pi] == '*') {
        at(pi + 1, si) = 1u;
        if (si < slen && path_[si] != '/') {
          at(pi, si + 1) = 1u;
        }
        continue;
      }

      // Single-character `?`: matches any single non-`/` character.
      if (pattern[pi] == '?') {
        if (si < slen && path_[si] != '/') {
          at(pi + 1, si + 1) = 1u;
        }
        continue;
      }

      // Literal character match.
      if (si < slen && path_[si] == pattern[pi]) {
        at(pi + 1, si + 1) = 1u;
      }
    }
  }
  return at(plen, slen) != 0u;
}

}  // namespace sv::spine

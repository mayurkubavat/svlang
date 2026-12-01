#include "sv/lsp/server.hpp"

#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::lsp {

namespace {

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\r') {
      out.append("\\r");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

// Lightweight JSON value extractor for LSP JSON-RPC 2.0 payloads (zero third-party deps).
std::optional<std::string> ExtractJsonString(std::string_view json, std::string_view key,
                                             size_t start_pos = 0) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t kpos = json.find(pat, start_pos);
  if (kpos == std::string_view::npos) {
    return std::nullopt;
  }
  size_t i = json.find(':', kpos + pat.size());
  if (i == std::string_view::npos) {
    return std::nullopt;
  }
  ++i;
  while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i])) != 0) {
    ++i;
  }
  if (i >= json.size() || json[i] != '"') {
    return std::nullopt;
  }
  ++i;
  std::string out;
  while (i < json.size() && json[i] != '"') {
    if (json[i] == '\\' && i + 1 < json.size()) {
      ++i;
      if (json[i] == 'n') {
        out.push_back('\n');
      } else if (json[i] == 'r') {
        out.push_back('\r');
      } else if (json[i] == 't') {
        out.push_back('\t');
      } else {
        out.push_back(json[i]);
      }
      ++i;
    } else {
      out.push_back(json[i++]);
    }
  }
  return out;
}

std::optional<int64_t> ExtractJsonInt(std::string_view json, std::string_view key,
                                      size_t start_pos = 0) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t kpos = json.find(pat, start_pos);
  if (kpos == std::string_view::npos) {
    return std::nullopt;
  }
  size_t i = json.find(':', kpos + pat.size());
  if (i == std::string_view::npos) {
    return std::nullopt;
  }
  ++i;
  while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i])) != 0) {
    ++i;
  }
  if (i >= json.size() ||
      (std::isdigit(static_cast<unsigned char>(json[i])) == 0 && json[i] != '-')) {
    return std::nullopt;
  }
  const size_t start = i;
  if (json[i] == '-') {
    ++i;
  }
  while (i < json.size() && std::isdigit(static_cast<unsigned char>(json[i])) != 0) {
    ++i;
  }
  return std::strtoll(std::string(json.substr(start, i - start)).c_str(), nullptr, 10);
}

std::string ExtractJsonRawId(std::string_view json) {
  if (auto n = ExtractJsonInt(json, "id"); n.has_value()) {
    return sv::Format("{}", *n);
  }
  if (auto s = ExtractJsonString(json, "id"); s.has_value()) {
    return EscapeJson(*s);
  }
  return "null";
}

std::pair<uint32_t, uint32_t> OffsetToLineCol0(std::string_view text, uint32_t offset) {
  uint32_t line = 0;
  uint32_t col = 0;
  for (uint32_t i = 0; i < offset && i < text.size(); ++i) {
    if (text[i] == '\n') {
      ++line;
      col = 0;
    } else {
      ++col;
    }
  }
  return {line, col};
}

}  // namespace

void LspServer::IndexDocument(DocumentEntry& doc) {
  doc.symbols.clear();
  doc.lint_result = lint::LintBuffer(doc.uri, doc.text, lint_opts_);

  syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer(doc.uri, doc.text);
  DiagnosticBag diags;
  syntax::PreprocessOptions pp_opts;
  pp_opts.diagnostics = &diags;
  syntax::Preprocessor pp(sm, pp_opts);
  auto toks = pp.PreprocessFiles({fid});
  if (!toks.has_value()) {
    return;
  }
  syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
  auto unit = syntax::ParseTokens(*toks, flags, &sm, &diags);
  if (!unit.has_value()) {
    return;
  }

  auto push_sym = [&](const std::string& name, std::string detail, uint32_t kind, SourceLoc loc) {
    doc.symbols.push_back(IndexedSymbol{
        .name = name,
        .detail = std::move(detail),
        .lsp_kind = kind,
        .uri = doc.uri,
        .line = loc.line > 0 ? loc.line - 1u : 0u,
        .column = loc.column > 0 ? loc.column - 1u : 0u,
    });
  };

  auto index_items = [&](const std::vector<syntax::ModuleItem>& items) {
    for (const syntax::ModuleItem& item : items) {
      if (const auto* cls = std::get_if<syntax::ClassDecl>(&item.node); cls != nullptr) {
        std::string det = cls->base_name.empty() ? "class" : ("class extends " + cls->base_name);
        push_sym(cls->name, std::move(det), 5u, cls->loc);
        for (const syntax::SubprogramDecl& sub : cls->methods) {
          push_sym(sub.name, sub.is_task ? "task" : "function", 6u, sub.loc);
        }
      } else if (const auto* sub = std::get_if<syntax::SubprogramDecl>(&item.node);
                 sub != nullptr) {
        push_sym(sub->name, sub->is_task ? "task" : "function", 12u, sub->loc);
      } else if (const auto* var = std::get_if<syntax::VarDecl>(&item.node); var != nullptr) {
        push_sym(var->name, "signal/variable", 13u, var->loc);
      } else if (const auto* param = std::get_if<syntax::ParamDecl>(&item.node); param != nullptr) {
        push_sym(param->name, param->is_localparam ? "localparam" : "parameter", 14u, param->loc);
      }
    }
  };

  index_items(unit->unit_items);
  for (const syntax::PackageDecl& pkg : unit->packages) {
    push_sym(pkg.name, "package", 4u, pkg.loc);
    index_items(pkg.items);
  }
  for (const syntax::ModuleDecl& mod : unit->modules) {
    push_sym(mod.name, mod.is_interface ? "interface" : "module", 2u, mod.loc);
    for (const syntax::PortDecl& p : mod.ports) {
      push_sym(p.name, "port", 13u, p.loc);
    }
    index_items(mod.items);
  }
}

std::string LspServer::BuildPublishDiagnostics(const DocumentEntry& doc) const {
  std::string out;
  out.reserve(256 + doc.lint_result.findings.size() * 128);
  out += R"({"jsonrpc":"2.0","method":"textDocument/publishDiagnostics","params":{"uri":)";
  out += EscapeJson(doc.uri);
  out += ",\"diagnostics\":[";
  for (size_t i = 0; i < doc.lint_result.findings.size(); ++i) {
    const lint::LintFinding& f = doc.lint_result.findings[i];
    const uint32_t l0 = f.line > 0 ? f.line - 1u : 0u;
    const uint32_t c0 = f.column > 0 ? f.column - 1u : 0u;
    const uint32_t sev = (f.severity == lint::LintSeverity::kError)
                             ? 1u
                             : ((f.severity == lint::LintSeverity::kWarning) ? 2u : 3u);
    if (i > 0) {
      out.push_back(',');
    }
    out += sv::Format(
        "{\"range\":{\"start\":{\"line\":{},\"character\":{}},\"end\":{\"line\":{},\"character\":{}"
        "}},"
        "\"severity\":{},\"code\":{},\"source\":\"svlang\",\"message\":{}}",
        l0, c0, l0, c0 + f.length, sev, EscapeJson(f.rule_id), EscapeJson(f.message));
  }
  out += "]}}";
  return out;
}

std::string LspServer::WordAtPosition(std::string_view text, uint32_t line0, uint32_t char0) const {
  uint32_t cur_line = 0;
  size_t pos = 0;
  while (pos < text.size() && cur_line < line0) {
    if (text[pos++] == '\n') {
      ++cur_line;
    }
  }
  size_t target = pos + char0;
  if (target >= text.size()) {
    return "";
  }
  auto is_ident = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
  };
  if (!is_ident(text[target]) && target > pos && is_ident(text[target - 1])) {
    --target;
  }
  if (!is_ident(text[target])) {
    return "";
  }
  size_t s = target;
  while (s > pos && is_ident(text[s - 1])) {
    --s;
  }
  size_t e = target;
  while (e < text.size() && is_ident(text[e])) {
    ++e;
  }
  return std::string(text.substr(s, e - s));
}

std::vector<std::string> LspServer::HandleJsonRpc(std::string_view message_json) {
  std::vector<std::string> outbound;
  const std::string method = ExtractJsonString(message_json, "method").value_or("");
  const std::string id_raw = ExtractJsonRawId(message_json);

  if (method == "initialize") {
    outbound.push_back(
        sv::Format("{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{"
                   "\"capabilities\":{"
                   "\"textDocumentSync\":1,"
                   "\"hoverProvider\":true,"
                   "\"definitionProvider\":true,"
                   "\"documentSymbolProvider\":true,"
                   "\"codeActionProvider\":true"
                   "},"
                   "\"serverInfo\":{\"name\":\"svlang-cpp\",\"version\":\"0.6.2\"}"
                   "}}",
                   id_raw));
    return outbound;
  }
  if (method == "initialized") {
    return outbound;
  }
  if (method == "shutdown") {
    shutdown_requested_ = true;
    outbound.push_back(sv::Format(R"({"jsonrpc":"2.0","id":{},"result":null})", id_raw));
    return outbound;
  }
  if (method == "exit") {
    exit_requested_ = true;
    return outbound;
  }
  if (method == "svlang/status") {
    outbound.push_back(
        sv::Format("{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{\"engine\":\"svlang/c++\","
                   "\"version\":\"0.6.2\",\"openDocuments\":{},\"registeredRules\":{}}}",
                   id_raw, docs_.size(), lint::RegisteredRuleIds().size()));
    return outbound;
  }

  if (method == "textDocument/didOpen") {
    const std::string uri = ExtractJsonString(message_json, "uri").value_or("");
    const std::string text = ExtractJsonString(message_json, "text").value_or("");
    const int32_t ver = static_cast<int32_t>(ExtractJsonInt(message_json, "version").value_or(0));
    if (!uri.empty()) {
      DocumentEntry& doc = docs_[uri];
      doc.uri = uri;
      doc.text = text;
      doc.version = ver;
      IndexDocument(doc);
      outbound.push_back(BuildPublishDiagnostics(doc));
    }
    return outbound;
  }
  if (method == "textDocument/didChange") {
    const std::string uri = ExtractJsonString(message_json, "uri").value_or("");
    const std::string text = ExtractJsonString(message_json, "text").value_or("");
    const int32_t ver = static_cast<int32_t>(ExtractJsonInt(message_json, "version").value_or(0));
    if (auto it = docs_.find(uri); it != docs_.end()) {
      it->second.text = text;
      it->second.version = ver;
      IndexDocument(it->second);
      outbound.push_back(BuildPublishDiagnostics(it->second));
    }
    return outbound;
  }
  if (method == "textDocument/didClose") {
    const std::string uri = ExtractJsonString(message_json, "uri").value_or("");
    docs_.erase(uri);
    return outbound;
  }

  if (method == "textDocument/documentSymbol") {
    const std::string uri = ExtractJsonString(message_json, "uri").value_or("");
    std::string arr = "[";
    if (auto it = docs_.find(uri); it != docs_.end()) {
      for (size_t i = 0; i < it->second.symbols.size(); ++i) {
        const IndexedSymbol& s = it->second.symbols[i];
        if (i > 0) {
          arr.push_back(',');
        }
        arr += sv::Format(
            "{\"name\":{},\"detail\":{},\"kind\":{},"
            "\"range\":{\"start\":{\"line\":{},\"character\":{}},\"end\":{\"line\":{},"
            "\"character\":{}}},"
            "\"selectionRange\":{\"start\":{\"line\":{},\"character\":{}},\"end\":{\"line\":{},"
            "\"character\":{}}}}",
            EscapeJson(s.name), EscapeJson(s.detail), s.lsp_kind, s.line, s.column, s.line,
            s.column + static_cast<uint32_t>(s.name.size()), s.line, s.column, s.line,
            s.column + static_cast<uint32_t>(s.name.size()));
      }
    }
    arr.push_back(']');
    outbound.push_back(sv::Format(R"({"jsonrpc":"2.0","id":{},"result":{}})", id_raw, arr));
    return outbound;
  }

  if (method == "textDocument/definition" || method == "textDocument/hover") {
    const std::string uri = ExtractJsonString(message_json, "uri").value_or("");
    const uint32_t line0 = static_cast<uint32_t>(ExtractJsonInt(message_json, "line").value_or(0));
    const uint32_t char0 =
        static_cast<uint32_t>(ExtractJsonInt(message_json, "character").value_or(0));
    std::string word;
    if (auto it = docs_.find(uri); it != docs_.end()) {
      word = WordAtPosition(it->second.text, line0, char0);
    }

    const IndexedSymbol* found = nullptr;
    if (!word.empty()) {
      // Search active document first, then all open workspace documents.
      if (auto it = docs_.find(uri); it != docs_.end()) {
        for (const IndexedSymbol& s : it->second.symbols) {
          if (s.name == word) {
            found = &s;
            break;
          }
        }
      }
      if (found == nullptr) {
        for (const auto& [_, doc] : docs_) {
          for (const IndexedSymbol& s : doc.symbols) {
            if (s.name == word) {
              found = &s;
              break;
            }
          }
          if (found != nullptr) {
            break;
          }
        }
      }
    }

    if (method == "textDocument/definition") {
      if (found != nullptr) {
        outbound.push_back(sv::Format(
            "{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{\"uri\":{},\"range\":{"
            "\"start\":{\"line\":{},\"character\":{}},\"end\":{\"line\":{},\"character\":{}}}}}",
            id_raw, EscapeJson(found->uri), found->line, found->column, found->line,
            found->column + static_cast<uint32_t>(found->name.size())));
      } else {
        outbound.push_back(sv::Format(R"({"jsonrpc":"2.0","id":{},"result":null})", id_raw));
      }
    } else {
      if (found != nullptr) {
        const std::string md =
            sv::Format("```systemverilog\n{} {}\n```", found->detail, found->name);
        outbound.push_back(sv::Format(
            "{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{\"contents\":{\"kind\":\"markdown\","
            "\"value\":{}}}}",
            id_raw, EscapeJson(md)));
      } else {
        outbound.push_back(sv::Format(R"({"jsonrpc":"2.0","id":{},"result":null})", id_raw));
      }
    }
    return outbound;
  }

  if (method == "textDocument/codeAction") {
    const std::string uri = ExtractJsonString(message_json, "uri").value_or("");
    std::string actions = "[";
    bool first = true;
    if (auto it = docs_.find(uri); it != docs_.end()) {
      const DocumentEntry& doc = it->second;
      for (const lint::LintFinding& f : doc.lint_result.findings) {
        if (!f.fix.has_value()) {
          continue;
        }
        const lint::LintFix& fx = *f.fix;
        if (fx.edits.empty() || fx.EffectiveSafety() == lint::FixSafety::kDisplayOnly) {
          continue;
        }
        if (!first) {
          actions.push_back(',');
        }
        first = false;
        std::string edit_list;
        for (size_t ei = 0; ei < fx.edits.size(); ++ei) {
          if (ei > 0) {
            edit_list.push_back(',');
          }
          const lint::TextEdit& e = fx.edits[ei];
          const auto [sl, sc] = OffsetToLineCol0(doc.text, e.byte_offset);
          const auto [el, ec] = OffsetToLineCol0(doc.text, e.byte_offset + e.byte_length);
          edit_list += sv::Format(
              "{\"range\":{\"start\":{\"line\":{},\"character\":{}},\"end\":{\"line\":{},"
              "\"character\":{}}},\"newText\":{}}",
              sl, sc, el, ec, EscapeJson(e.replacement));
        }
        actions +=
            sv::Format(R"({{"title":{},"kind":"quickfix","edit":{{"changes":{{{}:[{}]}}}}}})",
                       EscapeJson(fx.title), EscapeJson(uri), edit_list);
      }
    }
    actions.push_back(']');
    outbound.push_back(sv::Format(R"({"jsonrpc":"2.0","id":{},"result":{}})", id_raw, actions));
    return outbound;
  }

  return outbound;
}

int LspServer::RunStdio(std::FILE* in, std::FILE* out) {
  while (!exit_requested_) {
    size_t content_length = 0;
    bool got_header = false;
    while (true) {
      std::array<char, 512> buf{};
      if (std::fgets(buf.data(), static_cast<int>(buf.size()), in) == nullptr) {
        return shutdown_requested_ ? 0 : 1;
      }
      const std::string_view line(buf.data());
      if (line == "\r\n" || line == "\n") {
        break;
      }
      got_header = true;
      if (line.starts_with("Content-Length:")) {
        content_length = std::strtoul(buf.data() + 15, nullptr, 10);
      }
    }
    if (!got_header || content_length == 0) {
      continue;
    }
    std::string payload(content_length, '\0');
    if (std::fread(payload.data(), 1, content_length, in) != content_length) {
      return shutdown_requested_ ? 0 : 1;
    }
    const auto replies = HandleJsonRpc(payload);
    for (const std::string& msg : replies) {
      const std::string hdr = sv::Format("Content-Length: {}\r\n\r\n", msg.size());
      std::fwrite(hdr.data(), 1, hdr.size(), out);
      std::fwrite(msg.data(), 1, msg.size(), out);
      std::fflush(out);
    }
  }
  return shutdown_requested_ ? 0 : 1;
}

}  // namespace sv::lsp

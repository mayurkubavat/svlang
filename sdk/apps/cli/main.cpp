/// @file
/// @brief Standalone pure-C++23 `svlang-cpp` parity CLI driver.
///
/// Invariant: maps `sv::ErrorCode` deterministically to semantic CLI exit codes `0..5`.

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/waiver.hpp"
#include "sv/db/svdb.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_sc/systemc.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/lint/linter.hpp"
#include "sv/lsp/server.hpp"
#include "sv/mcp/server.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace {

void PrintUsage() {
  std::fputs(
      "Usage: svlang-cpp <check|hier|lex|netlist|btor2|aiger|yosys> [options] <files...>\n"
      "Options:\n"
      "  -I <dir>               Add include directory\n"
      "  -D NAME[=VAL]          Define preprocessor macro\n"
      "  -G NAME=VAL            Override top-level parameter\n"
      "  --top <mod>               Top module name\n"
      "  --allow-no-modules        Permit package/class-only compilation units\n"
      "  --max-generate-iters <N>  Maximum iterations per generate-for loop (default 65536)\n"
      "  --max-const-func-steps <N> Maximum statement steps per constant function (default "
      "1048576)\n"
      "  --max-const-func-depth <N> Maximum recursion depth per constant function (default 32, max "
      "1024)\n"
      "  -vcs-compat, --vcs-compat Enable legacy syntax compatibility mode\n"
      "  --netlist              Lower to word-level RTL netlist and dump (for `check`)\n"
      "  --blast-memories <N>   Blast memories with depth <= N to flip-flops\n"
      "  --allow-four-state-ops Allow 4-state equality ops in netlist lowering\n"
      "  --skip-initial-checks  Skip immediate asserts in `initial` blocks\n"
      "  --isunknown-is-false   Lower `$isunknown(x)` to 1'b0 in 2-state mode\n"
      "  --diag-format=human|json|sarif\n"
      "  --list-diagnostics     Print full diagnostic catalog (human or --diag-format=json)\n"
      "  -W<target>             Enable warning target\n"
      "  -Wno-<target>          Suppress warning target\n"
      "  -Werror[=<target>]     Promote warnings (or target) to errors\n"
      "  -Wno-error[=<target>]  Do not promote warnings (or target) to errors\n"
      "  -Wwarn=<target>        Demote relaxable error target to warning\n"
      "  --strict-ieee          Enforce relaxable IEEE errors and strict-IEEE warnings\n"
      "  --waivers <file.toml>  Load Layer 2 TOML waiver rules\n"
      "  --waiver-report        Print waiver utilization report to stderr\n"
      "  --trivia               Verify lossless trivia round-trip (for `lex`)\n",
      stderr);
}

void PrintHierarchy(const sv::sema::ElaboratedInstance& inst, int depth) {
  for (int i = 0; i < depth; ++i) {
    std::fputs("  ", stdout);
  }
  std::fprintf(stdout, "%s (%s) signals=%zu ports=%zu\n", inst.full_path.c_str(),
               inst.module_name.c_str(), inst.Signals().size(), inst.Ports().size());
  for (const auto& child : inst.children) {
    PrintHierarchy(child, depth + 1);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    PrintUsage();
    return static_cast<int>(sv::ExitCode::kUsage);
  }

  const std::string_view subcmd = argv[1];
  if (subcmd == "--help" || subcmd == "-h") {
    PrintUsage();
    return 0;
  }
  if (subcmd == "--list-diagnostics") {
    sv::DiagnosticFormat catalog_fmt = sv::DiagnosticFormat::kHuman;
    for (int i = 2; i < argc; ++i) {
      const std::string_view arg = argv[i];
      if (arg.starts_with("--diag-format=")) {
        const auto parsed = sv::ParseDiagnosticFormat(arg.substr(14));
        if (!parsed.has_value()) {
          std::fprintf(stderr, "svlang-cpp: invalid --diag-format value\n");
          return static_cast<int>(sv::ExitCode::kUsage);
        }
        catalog_fmt = *parsed;
      } else {
        std::fprintf(stderr, "svlang-cpp: unknown option '%s'\n", argv[i]);
        return static_cast<int>(sv::ExitCode::kUsage);
      }
    }
    const std::string out = (catalog_fmt == sv::DiagnosticFormat::kJson)
                                ? sv::FormatDiagnosticCatalogJson() + "\n"
                                : sv::FormatDiagnosticCatalogHuman();
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
  }
  if (subcmd != "check" && subcmd != "hier" && subcmd != "lex" && subcmd != "netlist" &&
      subcmd != "btor2" && subcmd != "aiger" && subcmd != "yosys" && subcmd != "upf-check" &&
      subcmd != "kdb-save" && subcmd != "kdb-info" && subcmd != "formal-bundle" &&
      subcmd != "cex-replay" && subcmd != "lint" && subcmd != "lsp" && subcmd != "mcp") {
    std::fprintf(stderr, "svlang-cpp: unknown subcommand '%s'\n", argv[1]);
    PrintUsage();
    return static_cast<int>(sv::ExitCode::kUsage);
  }

  if (subcmd == "lsp") {
    sv::lsp::LspServer server;
    return server.RunStdio();
  }

  if (subcmd == "mcp") {
    sv::mcp::McpServer server;
    if (const auto st = sv::ir_sc::RegisterSystemCPlugin(server.Plugins()); !st.has_value()) {
      std::fprintf(stderr, "%s\n", st.error().Format().c_str());
      return static_cast<int>(sv::ExitCode::kWatchdog);
    }
    if (const auto st = sv::ir_sdc::RegisterSdcPlugin(server.Plugins()); !st.has_value()) {
      std::fprintf(stderr, "%s\n", st.error().Format().c_str());
      return static_cast<int>(sv::ExitCode::kWatchdog);
    }
    if (const auto st = sv::ir_rdl::RegisterRdlPlugin(server.Plugins()); !st.has_value()) {
      std::fprintf(stderr, "%s\n", st.error().Format().c_str());
      return static_cast<int>(sv::ExitCode::kWatchdog);
    }
    return server.RunStdio(std::cin, std::cout);
  }

  sv::syntax::SourceManager sources;
  sv::syntax::PreprocessOptions pp_opts;
  sv::sema::ElaborateOptions elab_opts;
  sv::ir_rtl::LowerOptions lower_opts;
  sv::lint::LintOptions lint_opts;
  sv::lint::FixApplyOptions fix_opts;
  bool do_fix = false;
  bool fix_dry_run = false;
  bool lint_json = false;
  std::string lint_json_out;
  sv::DiagnosticFormat diag_fmt = sv::DiagnosticFormat::kHuman;
  bool list_diagnostics = false;
  bool waiver_report = false;
  std::vector<std::string> warning_flags;
  std::vector<std::filesystem::path> waiver_files;
  bool verify_trivia = false;
  bool do_netlist = (subcmd == "netlist" || subcmd == "btor2" || subcmd == "aiger" ||
                     subcmd == "yosys" || subcmd == "kdb-save" || subcmd == "formal-bundle");
  std::string upf_path;
  std::string out_path;
  std::vector<std::filesystem::path> files;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "-I" && i + 1 < argc) {
      const char* inc = argv[++i];
      sources.AddIncludeDir(inc);
      lint_opts.include_dirs.emplace_back(inc);
    } else if (arg.starts_with("-I") && arg.size() > 2) {
      const std::string inc(arg.substr(2));
      sources.AddIncludeDir(inc);
      lint_opts.include_dirs.emplace_back(inc);
    } else if (arg == "-D" && i + 1 < argc) {
      const std::string_view kv = argv[++i];
      const size_t eq = kv.find('=');
      if (eq == std::string_view::npos) {
        pp_opts.initial_defines.emplace(std::string(kv), "1");
      } else {
        pp_opts.initial_defines.emplace(std::string(kv.substr(0, eq)),
                                        std::string(kv.substr(eq + 1)));
      }
    } else if (arg == "-G" && i + 1 < argc) {
      const std::string_view kv = argv[++i];
      const size_t eq = kv.find('=');
      if (eq != std::string_view::npos) {
        elab_opts.param_overrides.emplace(std::string(kv.substr(0, eq)),
                                          std::string(kv.substr(eq + 1)));
      }
    } else if (arg == "--top" && i + 1 < argc) {
      elab_opts.top_module = argv[++i];
    } else if (arg == "--allow-no-modules") {
      elab_opts.allow_no_modules = true;
    } else if (arg == "--max-generate-iters" || arg.starts_with("--max-generate-iters=")) {
      std::string_view val_sv;
      if (arg == "--max-generate-iters") {
        if (i + 1 >= argc) {
          std::fprintf(stderr, "error: --max-generate-iters requires a positive integer value\n");
          return static_cast<int>(sv::ExitCode::kUsage);
        }
        val_sv = argv[++i];
      } else {
        val_sv = arg.substr(21);
      }
      uint64_t parsed = 0;
      const auto [ptr, ec] = std::from_chars(val_sv.data(), val_sv.data() + val_sv.size(), parsed);
      if (val_sv.empty() || ec != std::errc{} || ptr != val_sv.data() + val_sv.size() ||
          parsed == 0u || parsed > std::numeric_limits<uint32_t>::max()) {
        std::fprintf(stderr, "error: invalid --max-generate-iters value '%.*s' (expected 1..%u)\n",
                     static_cast<int>(val_sv.size()), val_sv.data(),
                     std::numeric_limits<uint32_t>::max());
        return static_cast<int>(sv::ExitCode::kUsage);
      }
      elab_opts.max_generate_iters = static_cast<uint32_t>(parsed);
    } else if (arg == "--max-const-func-steps" || arg.starts_with("--max-const-func-steps=")) {
      std::string_view val_sv;
      if (arg == "--max-const-func-steps") {
        if (i + 1 >= argc) {
          std::fprintf(stderr, "error: --max-const-func-steps requires a positive integer value\n");
          return static_cast<int>(sv::ExitCode::kUsage);
        }
        val_sv = argv[++i];
      } else {
        val_sv = arg.substr(23);
      }
      uint64_t parsed = 0;
      const auto [ptr, ec] = std::from_chars(val_sv.data(), val_sv.data() + val_sv.size(), parsed);
      if (val_sv.empty() || ec != std::errc{} || ptr != val_sv.data() + val_sv.size() ||
          parsed == 0u || parsed > std::numeric_limits<uint32_t>::max()) {
        std::fprintf(
            stderr, "error: invalid --max-const-func-steps value '%.*s' (expected 1..%u)\n",
            static_cast<int>(val_sv.size()), val_sv.data(), std::numeric_limits<uint32_t>::max());
        return static_cast<int>(sv::ExitCode::kUsage);
      }
      elab_opts.max_const_func_steps = static_cast<uint32_t>(parsed);
    } else if (arg == "--max-const-func-depth" || arg.starts_with("--max-const-func-depth=")) {
      constexpr uint32_t kMaxSafeConstFuncDepth = 1024u;
      std::string_view val_sv;
      if (arg == "--max-const-func-depth") {
        if (i + 1 >= argc) {
          std::fprintf(stderr, "error: --max-const-func-depth requires a positive integer value\n");
          return static_cast<int>(sv::ExitCode::kUsage);
        }
        val_sv = argv[++i];
      } else {
        val_sv = arg.substr(23);
      }
      uint64_t parsed = 0;
      const auto [ptr, ec] = std::from_chars(val_sv.data(), val_sv.data() + val_sv.size(), parsed);
      if (val_sv.empty() || ec != std::errc{} || ptr != val_sv.data() + val_sv.size() ||
          parsed == 0u || parsed > kMaxSafeConstFuncDepth) {
        std::fprintf(stderr,
                     "error: invalid --max-const-func-depth value '%.*s' (expected 1..%u)\n",
                     static_cast<int>(val_sv.size()), val_sv.data(), kMaxSafeConstFuncDepth);
        return static_cast<int>(sv::ExitCode::kUsage);
      }
      elab_opts.max_const_func_depth = static_cast<uint32_t>(parsed);
    } else if (arg == "-vcs-compat" || arg == "--vcs-compat") {
      pp_opts.vcs_compat_ops = true;
      elab_opts.vcs_compat = true;
    } else if (arg == "--netlist") {
      do_netlist = true;
    } else if (arg == "--blast-memories" && i + 1 < argc) {
      lower_opts.blast_memories = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--allow-four-state-ops") {
      lower_opts.allow_four_state_ops = true;
    } else if (arg == "--skip-initial-checks") {
      lower_opts.skip_initial_checks = true;
    } else if (arg == "--isunknown-is-false") {
      lower_opts.isunknown_is_false = true;
    } else if (arg == "--tristate-checks") {
      lower_opts.tristate_checks = true;
    } else if (arg == "--upf" && i + 1 < argc) {
      upf_path = argv[++i];
    } else if (arg == "-o" && i + 1 < argc) {
      out_path = argv[++i];
    } else if ((arg == "--rule" || arg == "--select") && i + 1 < argc) {
      lint_opts.select.emplace_back(argv[++i]);
    } else if (arg.starts_with("--rule=")) {
      lint_opts.select.emplace_back(arg.substr(7));
    } else if (arg.starts_with("--select=")) {
      lint_opts.select.emplace_back(arg.substr(9));
    } else if (arg == "--ignore" && i + 1 < argc) {
      lint_opts.ignore.emplace_back(argv[++i]);
    } else if (arg == "--fix") {
      do_fix = true;
    } else if (arg == "--fix-dry-run") {
      fix_dry_run = true;
    } else if (arg == "--unsafe-fixes") {
      fix_opts.unsafe_ok = true;
    } else if (arg == "--fix-rule" && i + 1 < argc) {
      fix_opts.only_rules.emplace_back(argv[++i]);
    } else if (arg.starts_with("--fix-rule=")) {
      fix_opts.only_rules.emplace_back(arg.substr(11));
    } else if (arg == "--json") {
      lint_json = true;
      if (i + 1 < argc) {
        const std::string_view next = argv[i + 1];
        if (next == "-" || next.ends_with(".json")) {
          lint_json_out = argv[++i];
        }
      }
    } else if (arg.starts_with("--json=")) {
      lint_json = true;
      lint_json_out = std::string(arg.substr(7));
    } else if (arg == "--format" && i + 1 < argc) {
      const std::string_view fmt_arg = argv[++i];
      if (fmt_arg == "json") {
        lint_json = true;
      }
    } else if (arg == "--list-rules") {
      for (const std::string& rid : sv::lint::RegisteredRuleIds()) {
        std::fprintf(stdout, "%s\n", rid.c_str());
      }
      return 0;
    } else if (arg == "--list-diagnostics") {
      list_diagnostics = true;
    } else if (arg == "--strict-ieee") {
      warning_flags.emplace_back("--strict-ieee");
    } else if (arg == "--waivers") {
      if (i + 1 >= argc) {
        std::fputs("svlang-cpp: '--waivers' requires a file path argument\n", stderr);
        return static_cast<int>(sv::ExitCode::kUsage);
      }
      waiver_files.emplace_back(argv[++i]);
    } else if (arg.starts_with("--waivers=") && arg.size() > 10) {
      waiver_files.emplace_back(std::string(arg.substr(10)));
    } else if (arg == "--waiver-report") {
      waiver_report = true;
    } else if (arg.starts_with("-W") && arg.size() > 2) {
      warning_flags.emplace_back(arg);
    } else if (arg == "--trivia") {
      verify_trivia = true;
    } else if (arg.starts_with("--diag-format=")) {
      const auto parsed = sv::ParseDiagnosticFormat(arg.substr(14));
      if (!parsed.has_value()) {
        std::fprintf(stderr, "svlang-cpp: invalid --diag-format value\n");
        return static_cast<int>(sv::ExitCode::kUsage);
      }
      diag_fmt = *parsed;
    } else if (!arg.empty() && arg[0] == '-') {
      std::fprintf(stderr, "svlang-cpp: unknown option '%s'\n", argv[i]);
      return static_cast<int>(sv::ExitCode::kUsage);
    } else {
      files.emplace_back(argv[i]);
    }
  }

  if (list_diagnostics) {
    const std::string out = (diag_fmt == sv::DiagnosticFormat::kJson)
                                ? sv::FormatDiagnosticCatalogJson() + "\n"
                                : sv::FormatDiagnosticCatalogHuman();
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
  }

  if (subcmd == "lint") {
    if (files.empty()) {
      std::fputs("svlang-cpp lint: no input files\n", stderr);
      return static_cast<int>(sv::ExitCode::kUsage);
    }
    std::vector<std::vector<std::string>> per_file_tlm(files.size());
    std::vector<std::vector<std::string>> per_file_reads(files.size());
    if (files.size() > 1) {
      for (size_t i = 0; i < files.size(); ++i) {
        std::ifstream ifs(files[i], std::ios::binary);
        if (!ifs.is_open()) {
          continue;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string buf = ss.str();
        sv::lint::CollectTlmConnectedPorts(buf, per_file_tlm[i]);
        sv::lint::CollectExternalMemberReads(buf, per_file_reads[i]);
      }
    }

    sv::lint::LintResult combined;
    for (size_t i = 0; i < files.size(); ++i) {
      const auto& fpath = files[i];
      sv::lint::LintOptions file_opts = lint_opts;
      if (files.size() > 1) {
        std::unordered_set<std::string> seen_tlm(file_opts.external_tlm_connects.begin(),
                                                 file_opts.external_tlm_connects.end());
        std::unordered_set<std::string> seen_reads(file_opts.external_member_reads.begin(),
                                                   file_opts.external_member_reads.end());
        for (size_t j = 0; j < files.size(); ++j) {
          if (j == i) {
            continue;
          }
          for (const std::string& p : per_file_tlm[j]) {
            if (seen_tlm.insert(p).second) {
              file_opts.external_tlm_connects.push_back(p);
            }
          }
          for (const std::string& r : per_file_reads[j]) {
            if (seen_reads.insert(r).second) {
              file_opts.external_member_reads.push_back(r);
            }
          }
        }
      }
      sv::lint::LintOptions fix_file_opts = file_opts;
      fix_file_opts.include_dirs.push_back(fpath.parent_path());

      if (do_fix || fix_dry_run) {
        std::ifstream ifs(fpath, std::ios::binary);
        if (!ifs.is_open()) {
          std::fprintf(stderr, "svlang-cpp lint: cannot open '%s'\n", fpath.c_str());
          return 1;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string orig = ss.str();

        if (fix_dry_run && !do_fix) {
          sv::lint::LintOptions chk_opts = fix_file_opts;
          if (!chk_opts.select.empty() && !sv::lint::IsRuleEnabled(chk_opts, "CMP-ERR-001")) {
            chk_opts.select.emplace_back("CMP-ERR-001");
          }
          const auto chk_res = sv::lint::LintBuffer(fpath.string(), orig, chk_opts);
          bool has_cmp_err = false;
          for (const auto& f : chk_res.findings) {
            if (f.rule_id == "CMP-ERR-001") {
              has_cmp_err = true;
              break;
            }
          }
          if (!has_cmp_err) {
            const auto applied =
                sv::lint::ApplyFixes(orig, fpath.string(), chk_res.findings, fix_opts);
            if (!applied.unified_diff.empty()) {
              std::fwrite(applied.unified_diff.data(), 1, applied.unified_diff.size(), stdout);
            }
          }
        } else {
          const std::string fixed =
              sv::lint::ApplyFixesToFixedPoint(fpath.string(), orig, fix_file_opts, fix_opts, 10);
          if (fixed != orig) {
            std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
            ofs.write(fixed.data(), static_cast<std::streamsize>(fixed.size()));
          }
        }
      }

      auto res = sv::lint::LintFile(fpath, file_opts);
      if (!res.has_value()) {
        std::fprintf(stderr, "%s\n", res.error().Format().c_str());
        return 1;
      }
      combined.waived_count += res->waived_count;
      combined.error_count += res->error_count;
      combined.warning_count += res->warning_count;
      for (auto& f : res->findings) {
        combined.findings.push_back(std::move(f));
      }
    }
    if (lint_json) {
      const std::string j = sv::lint::RenderLintJson(combined);
      if (!lint_json_out.empty() && lint_json_out != "-") {
        std::ofstream ofs(lint_json_out, std::ios::binary | std::ios::trunc);
        ofs.write(j.data(), static_cast<std::streamsize>(j.size()));
      } else {
        std::fwrite(j.data(), 1, j.size(), stdout);
      }
    } else if (!fix_dry_run || do_fix) {
      for (const auto& f : combined.findings) {
        const char* sev = (f.severity == sv::lint::LintSeverity::kError) ? "error" : "warning";
        std::fprintf(stdout, "%s:%u:%u: %s[%s]: %s\n", f.file.c_str(), f.line, f.column, sev,
                     f.rule_id.c_str(), f.message.c_str());
      }
    }
    return combined.error_count > 0 ? 1 : 0;
  }

  if (subcmd == "kdb-info") {
    if (files.size() != 1) {
      std::fputs("svlang-cpp kdb-info: expected one .svkdb file\n", stderr);
      return static_cast<int>(sv::ExitCode::kUsage);
    }
    auto snap = sv::kdb::LoadKdbFile(files[0]);
    if (!snap.has_value()) {
      std::fprintf(stderr, "%s\n", snap.error().Format().c_str());
      return 1;
    }
    std::fprintf(stdout,
                 "svkdb v%u producer=%s top=%s values=%zu states=%zu memories=%zu ports=%zu "
                 "checks=%zu upf=%s\n",
                 snap->format_version, snap->producer.c_str(), snap->netlist.top_name.c_str(),
                 snap->netlist.values.size(), snap->netlist.states.size(),
                 snap->netlist.memories.size(), snap->netlist.ports.size(),
                 snap->netlist.checks.size(), snap->power_intent.has_value() ? "yes" : "no");
    return 0;
  }

  if (subcmd == "cex-replay") {
    if (files.size() != 2) {
      std::fputs("svlang-cpp cex-replay: expected <design.svkdb> <witness.btor2>\n", stderr);
      return static_cast<int>(sv::ExitCode::kUsage);
    }
    auto snap = sv::kdb::LoadKdbFile(files[0]);
    if (!snap.has_value()) {
      std::fprintf(stderr, "%s\n", snap.error().Format().c_str());
      return 1;
    }
    std::ifstream ifs(files[1]);
    if (!ifs.is_open()) {
      std::fprintf(stderr, "svlang-cpp: cannot open witness '%s'\n", files[1].c_str());
      return 1;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    auto trace = sv::kdb::ParseBtor2Witness(ss.str(), snap->netlist);
    if (!trace.has_value()) {
      std::fprintf(stderr, "%s\n", trace.error().Format().c_str());
      return 1;
    }
    auto tb = sv::kdb::EmitReplayTestbench(*trace, snap->netlist);
    if (!tb.has_value()) {
      std::fprintf(stderr, "%s\n", tb.error().Format().c_str());
      return 1;
    }
    if (!out_path.empty()) {
      std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
      ofs.write(tb->data(), static_cast<std::streamsize>(tb->size()));
    } else {
      std::fwrite(tb->data(), 1, tb->size(), stdout);
    }
    return 0;
  }

  if (subcmd == "upf-check") {
    if (files.empty()) {
      std::fputs("svlang-cpp upf-check: expected <file.upf>\n", stderr);
      return static_cast<int>(sv::ExitCode::kUsage);
    }
    auto intent = sv::ir_power::ParseUpfFile(files[0]);
    if (!intent.has_value()) {
      std::fprintf(stderr, "%s\n", intent.error().Format().c_str());
      return 1;
    }
    const auto viols = sv::ir_power::ValidatePowerIntent(*intent);
    const std::string json = sv::ir_power::DumpPowerIntentJson(*intent);
    std::fwrite(json.data(), 1, json.size(), stdout);
    bool has_err = false;
    for (const auto& v : viols) {
      std::fprintf(stderr, "[%s] %s\n", v.rule_id.c_str(), v.message.c_str());
      if (v.severity == sv::ir_power::LpViolationSeverity::kError) {
        has_err = true;
      }
    }
    return has_err ? 1 : 0;
  }

  if (files.empty()) {
    std::fputs("svlang-cpp: no input files\n", stderr);
    return static_cast<int>(sv::ExitCode::kUsage);
  }

  std::vector<uint32_t> file_ids;
  file_ids.reserve(files.size());
  for (const auto& path : files) {
    auto loaded = sources.LoadFile(path);
    if (!loaded.has_value()) {
      std::fprintf(stderr, "%s\n", loaded.error().Format().c_str());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    file_ids.push_back(*loaded);
  }

  if (subcmd == "lex") {
    for (uint32_t fid : file_ids) {
      auto toks = sv::syntax::LexBuffer(sources, fid, 0, 0, nullptr,
                                        sv::syntax::LexOptions{.capture_trivia = verify_trivia});
      if (!toks.has_value()) {
        std::fprintf(stderr, "%s\n", toks.error().Format().c_str());
        return static_cast<int>(toks.error().CliExitCode());
      }
      if (verify_trivia) {
        const auto* sf = sources.GetFile(fid);
        const std::string recon = sv::syntax::ReconstructSource(*toks);
        if (sf == nullptr || recon != sf->content) {
          std::fprintf(stderr, "svlang-cpp: lossless trivia mismatch in %s\n",
                       sf != nullptr ? sf->path.c_str() : "<unknown>");
          return static_cast<int>(sv::ExitCode::kWatchdog);
        }
      }
      std::fprintf(stdout, "%s: %zu tokens\n", sources.GetFile(fid)->path.c_str(), toks->size());
    }
    return 0;
  }

  sv::DiagnosticBag diags;
  diags.SetSourceLookup(sources.MakeSourceLookup());
  for (const std::string& wf : warning_flags) {
    if (!diags.ApplyWarningFlag(wf)) {
      std::fprintf(stderr, "svlang-cpp: invalid diagnostic flag '%s'\n", wf.c_str());
      return static_cast<int>(sv::ExitCode::kUsage);
    }
  }
  if (!waiver_files.empty()) {
    sv::WaiverSet merged_waivers;
    for (const auto& wp : waiver_files) {
      auto loaded = sv::LoadWaiverFile(wp);
      if (!loaded.has_value()) {
        std::fprintf(stderr, "svlang-cpp: %s\n", loaded.error().Format().c_str());
        return static_cast<int>(loaded.error().CliExitCode());
      }
      merged_waivers.AppendFrom(*loaded);
    }
    diags.SetWaiverSet(std::make_shared<const sv::WaiverSet>(std::move(merged_waivers)));
  }
  sv::InlineWaiverTable inline_waiver_acc;
  size_t scanned_source_files = 0;
  auto scan_new_source_files = [&]() {
    const auto& all_files = sources.Files();
    bool added = false;
    while (scanned_source_files < all_files.size()) {
      const auto& sf = all_files[scanned_source_files++];
      const size_t before = inline_waiver_acc.Size();
      sv::ScanInlineWaivers(sf.path, sf.content, inline_waiver_acc);
      if (inline_waiver_acc.Size() > before) {
        added = true;
      }
    }
    if (added) {
      diags.SetInlineWaivers(std::make_shared<const sv::InlineWaiverTable>(inline_waiver_acc));
    }
  };
  scan_new_source_files();
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sources, pp_opts);
  auto pp_out = pp.PreprocessFiles(file_ids);
  // Scan any `` `include ``d header files loaded during preprocessing so inline pragmas
  // inside `.svh` headers apply to parsing, elaboration, and netlist lowering.
  scan_new_source_files();
  sv::syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};

  std::optional<sv::syntax::CompilationUnit> parsed_unit;
  std::optional<sv::sema::ElaboratedDesign> elaborated;
  if (pp_out.has_value() && !diags.HasErrors()) {
    auto parsed = sv::syntax::ParseTokens(*pp_out, flags, &sources, &diags);
    // Release flat token stream before elaboration/netlist lowering to cut peak RAM.
    std::vector<sv::syntax::Token>{}.swap(pp_out->tokens);
    if (parsed.has_value() && !diags.HasErrors()) {
      parsed_unit = std::move(*parsed);
      elab_opts.sources = &sources;
      elab_opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*parsed_unit, elab_opts);
      if (elab.has_value()) {
        elaborated = std::move(*elab);
      } else if (!diags.HasErrors()) {
        diags.Emit(sv::Diagnostic::FromError(elab.error()));
      }
    } else if (!parsed.has_value() && !diags.HasErrors()) {
      diags.Emit(sv::Diagnostic::FromError(parsed.error()));
    }
  } else if (!pp_out.has_value() && !diags.HasErrors()) {
    diags.Emit(sv::Diagnostic::FromError(pp_out.error()));
  }

  std::optional<sv::ir_rtl::Netlist> netlist;
  if (do_netlist && elaborated.has_value() && !diags.HasErrors()) {
    auto nl_res = sv::ir_rtl::LowerToNetlist(*elaborated, lower_opts, &diags);
    if (nl_res.has_value()) {
      netlist = std::move(*nl_res);
    } else if (!diags.HasErrors()) {
      diags.Emit(sv::Diagnostic::FromError(nl_res.error()));
    }
  }

  const sv::SourceLookup lookup = sources.MakeSourceLookup();
  if (diag_fmt == sv::DiagnosticFormat::kJson) {
    const std::string out = sv::RenderJson(diags, lookup);
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fputc('\n', stdout);
  } else if (diag_fmt == sv::DiagnosticFormat::kSarif) {
    const std::string out = sv::RenderSarif(diags, lookup);
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fputc('\n', stdout);
  } else if (!diags.Empty()) {
    const std::string out = sv::RenderHuman(diags, lookup, false);
    std::fwrite(out.data(), 1, out.size(), stderr);
  }
  if (waiver_report && diags.GetWaiverSet() != nullptr) {
    const std::string report =
        (diag_fmt == sv::DiagnosticFormat::kJson)
            ? sv::FormatWaiverReportJson(*diags.GetWaiverSet(), diags.WaiverHitCounts()) + "\n"
            : sv::FormatWaiverReportHuman(*diags.GetWaiverSet(), diags.WaiverHitCounts());
    std::fwrite(report.data(), 1, report.size(), stderr);
  }

  if (diags.HasErrors()) {
    return static_cast<int>(diags.DetermineExitCode());
  }

  if (subcmd == "hier" && elaborated.has_value()) {
    for (const auto& root : elaborated->roots) {
      PrintHierarchy(root, 0);
    }
  } else if (netlist.has_value()) {
    if (subcmd == "btor2") {
      auto b = sv::ir_rtl::EmitBtor2(*netlist);
      if (!b.has_value()) {
        std::fprintf(stderr, "%s\n", b.error().Format().c_str());
        return static_cast<int>(b.error().CliExitCode());
      }
      std::fwrite(b->data(), 1, b->size(), stdout);
    } else if (subcmd == "aiger") {
      auto a = sv::ir_rtl::EmitAigerAscii(*netlist);
      if (!a.has_value()) {
        std::fprintf(stderr, "%s\n", a.error().Format().c_str());
        return static_cast<int>(a.error().CliExitCode());
      }
      std::fwrite(a->data(), 1, a->size(), stdout);
    } else if (subcmd == "yosys") {
      auto y = sv::ir_rtl::EmitYosysJson(*netlist);
      if (!y.has_value()) {
        std::fprintf(stderr, "%s\n", y.error().Format().c_str());
        return static_cast<int>(y.error().CliExitCode());
      }
      std::fwrite(y->data(), 1, y->size(), stdout);
      std::fputc('\n', stdout);
    } else if (subcmd == "kdb-save" || subcmd == "formal-bundle") {
      sv::kdb::KdbSnapshot snap;
      snap.netlist = std::move(*netlist);
      if (!upf_path.empty()) {
        auto pi = sv::ir_power::ParseUpfFile(upf_path);
        if (!pi.has_value()) {
          std::fprintf(stderr, "%s\n", pi.error().Format().c_str());
          return 1;
        }
        snap.power_intent = std::move(*pi);
      }
      if (subcmd == "kdb-save") {
        const std::filesystem::path target = out_path.empty() ? "design.svkdb" : out_path;
        if (auto st = sv::kdb::SaveKdbFile(snap, target); !st.has_value()) {
          std::fprintf(stderr, "%s\n", st.error().Format().c_str());
          return 1;
        }
      } else {
        const std::filesystem::path target = out_path.empty() ? "formal_bundle" : out_path;
        if (auto b = sv::kdb::EmitInformalBundle(snap, target); !b.has_value()) {
          std::fprintf(stderr, "%s\n", b.error().Format().c_str());
          return 1;
        }
      }
    } else {
      const std::string d = sv::ir_rtl::DumpNetlist(*netlist);
      std::fwrite(d.data(), 1, d.size(), stdout);
    }
  }
  return 0;
}

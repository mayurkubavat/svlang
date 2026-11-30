#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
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
      "  --top <mod>            Top module name\n"
      "  --allow-no-modules     Permit package/class-only compilation units\n"
      "  --netlist              Lower to word-level RTL netlist and dump (for `check`)\n"
      "  --blast-memories <N>   Blast memories with depth <= N to flip-flops\n"
      "  --allow-four-state-ops Allow 4-state equality ops in netlist lowering\n"
      "  --skip-initial-checks  Skip immediate asserts in `initial` blocks\n"
      "  --isunknown-is-false   Lower `$isunknown(x)` to 1'b0 in 2-state mode\n"
      "  --diag-format=human|json|sarif\n"
      "  --trivia               Verify lossless trivia round-trip (for `lex`)\n",
      stderr);
}

void PrintHierarchy(const sv::sema::ElaboratedInstance& inst, int depth) {
  for (int i = 0; i < depth; ++i) {
    std::fputs("  ", stdout);
  }
  std::fprintf(stdout, "%s (%s) signals=%zu ports=%zu\n", inst.full_path.c_str(),
               inst.module_name.c_str(), inst.signals.size(), inst.ports.size());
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
  if (subcmd != "check" && subcmd != "hier" && subcmd != "lex" && subcmd != "netlist" &&
      subcmd != "btor2" && subcmd != "aiger" && subcmd != "yosys") {
    std::fprintf(stderr, "svlang-cpp: unknown subcommand '%s'\n", argv[1]);
    PrintUsage();
    return static_cast<int>(sv::ExitCode::kUsage);
  }

  sv::syntax::SourceManager sources;
  sv::syntax::PreprocessOptions pp_opts;
  sv::sema::ElaborateOptions elab_opts;
  sv::ir_rtl::LowerOptions lower_opts;
  sv::DiagnosticFormat diag_fmt = sv::DiagnosticFormat::kHuman;
  bool verify_trivia = false;
  bool do_netlist =
      (subcmd == "netlist" || subcmd == "btor2" || subcmd == "aiger" || subcmd == "yosys");
  std::vector<std::filesystem::path> files;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "-I" && i + 1 < argc) {
      sources.AddIncludeDir(argv[++i]);
    } else if (arg.starts_with("-I") && arg.size() > 2) {
      sources.AddIncludeDir(std::string(arg.substr(2)));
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
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sources, pp_opts);
  auto pp_out = pp.PreprocessFiles(file_ids);
  sv::syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};

  std::optional<sv::syntax::CompilationUnit> parsed_unit;
  std::optional<sv::sema::ElaboratedDesign> elaborated;
  if (pp_out.has_value() && !diags.HasErrors()) {
    auto parsed = sv::syntax::ParseTokens(*pp_out, flags, &sources, &diags);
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
    } else {
      const std::string d = sv::ir_rtl::DumpNetlist(*netlist);
      std::fwrite(d.data(), 1, d.size(), stdout);
    }
  }
  return 0;
}

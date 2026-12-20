// Minimal Slang compile-check oracle for tools/gates/{ieee_gate,slang_unit_gate}.py.
// Parses and elaborates with upstream Slang (`--std 1800-2023`, `+incdir+`,
// `+define+`, `-f`, etc.) and exits 0 when zero compile errors occur, 1 on
// compile errors, 2 on bad CLI options or source-loading errors.
// Built as build/svlang_compile_check (`cmake --preset oracles && cmake --build build`).
#include <iostream>
#include <string_view>

#include <slang/diagnostics/Diagnostics.h>
#include <slang/parsing/Preprocessor.h>
#include <slang/util/BumpAllocator.h>

#include <slang/ast/Compilation.h>
#include <slang/driver/Driver.h>

int main(int argc, char** argv) {
    const bool preprocess = argc > 1 && std::string_view(argv[1]) == "--preprocess-only";
    if (preprocess) {
        ++argv;
        --argc;
    }
    slang::driver::Driver driver;
    driver.addStandardArgs();
    if (!driver.parseCommandLine(argc, argv) || !driver.processOptions()) {
        return 2;
    }
    if (preprocess) {
        // Consume the complete token stream without asking the parser or the
        // elaborator to accept a preprocessing-only fixture.
        auto sources = driver.sourceLoader.loadSources();
        if (sources.empty() || driver.diagEngine.getNumErrors()) {
            return 2;
        }
        slang::BumpAllocator alloc;
        slang::Diagnostics diagnostics;
        slang::parsing::Preprocessor pp(driver.sourceManager, alloc, diagnostics,
                                        driver.createParseOptionBag());
        for (auto it = sources.rbegin(); it != sources.rend(); ++it) {
            pp.pushSource(*it);
        }
        while (pp.next().kind != slang::parsing::TokenKind::EndOfFile) {}
        size_t errors = 0;
        for (const auto& diag : diagnostics) {
            errors += diag.isError();
        }
        std::cout << "errors " << errors << '\n';
        return errors == 0 ? 0 : 1;
    }
    if (!driver.parseAllSources()) {
        return 2;  // input or setup failure, not a semantic rejection
    }
    // Include driver analysis, e.g. conflicting continuous assignments.
    const bool ok = driver.runFullCompilation(/* quiet */ true);
    const auto errors = driver.diagEngine.getNumErrors();
    if (ok != (errors == 0)) {
        return 2;
    }
    std::cout << "errors " << errors << '\n';
    return errors == 0 ? 0 : 1;
}

/**
 * Shared LSP protocol payload interfaces, document selectors, presets,
 * and command allowlists for the svlang VS Code extension.
 */

/** Server lifecycle and lint summary status reported over `svlang/status`. */
export interface ServerStatus {
    state: 'indexing' | 'linting' | 'ready' | 'syntax' | 'standalone' | 'off' | 'error';
    hasConfig?: boolean;
    configPath?: string;
    preset?: string;
    trigger?: string;
    errors?: number;
    warnings?: number;
    files?: number;
    symbols?: number;
}

/** Zero-based LSP position. */
export interface LspPos {
    line: number;
    character: number;
}

/** Zero-based LSP range. */
export interface LspRange {
    start: LspPos;
    end: LspPos;
}

/** LSP location referencing a document URI and range. */
export interface LspLoc {
    uri: string;
    range: LspRange;
}

/** Named top-level module or UVM test reference reported by `svlang/projectInfo`. */
export interface ProjectSymbolRef {
    name: string;
    uri?: string;
    range?: LspRange;
}

/** Single source file entry in the resolved compile order. */
export interface ProjectCompileUnit {
    path: string;
    relPath: string;
    uri: string;
    kind: 'package' | 'interface' | 'module' | 'library' | 'source';
}

/** Discovered simulator `.f` / `.vc` filelist entry. */
export interface ProjectFilelistEntry {
    relPath: string;
    path: string;
    uri: string;
    active: boolean;
}

/** Relative/absolute path pair for include directories and collateral files. */
export interface ProjectDirEntry {
    relPath: string;
    path: string;
    uri: string;
}

/** Auto-linked external library summary (for example `$UVM_HOME`). */
export interface AutoLinkedLibrary {
    label: string;
    path: string;
    uri: string;
    fileCount: number;
}

/** Multi-target build or verification target descriptor. */
export interface ProjectTargetEntry {
    name: string;
    kind: 'rtl' | 'dv' | 'fpv' | string;
    top?: string | null;
    preset?: string | null;
    active: boolean;
    filelists: string[];
    sourceCount: number;
}

/** Non-SV hardware collateral files discovered in the workspace. */
export interface ProjectCollaterals {
    rdl: ProjectDirEntry[];
    ipxact: ProjectDirEntry[];
    sdc: ProjectDirEntry[];
    upf: ProjectDirEntry[];
}

/** Project discovery and compile-context payload returned by `svlang/projectInfo`. */
export interface ProjectInfo {
    mode: 'config' | 'filelist' | 'inferred';
    autoDiscover?: boolean;
    projectName: string;
    root: string;
    configPath?: string | null;
    hasWaivers?: boolean;
    waiverPath?: string;
    hasBaseline?: boolean;
    baselinePath?: string;
    svFiles: number;
    activeTarget?: string | null;
    defaultTarget?: string | null;
    targets?: ProjectTargetEntry[];
    collaterals?: ProjectCollaterals;
    activeFilelists: string[];
    discoveredFilelists: ProjectFilelistEntry[];
    includeDirs: ProjectDirEntry[];
    defines: string[];
    topModules: ProjectSymbolRef[];
    uvmTests: ProjectSymbolRef[];
    compileOrder: ProjectCompileUnit[];
    autoLinkedLibraries: AutoLinkedLibrary[];
    uvmNote?: string;
}

/** Response returned by `svlang/expandMacro`. */
export interface ExpandMacroResult {
    ok: boolean;
    error?: string;
    name?: string;
    callText?: string;
    expanded?: string;
    definition?: {
        uri: string;
        path: string;
        line: number;
        detail: string;
    } | null;
}

/** Response returned by `svlang/initProject`. */
export interface InitProjectResult {
    ok: boolean;
    error?: string;
    created?: string[];
    conflicts?: string[];
    uris?: string[];
    baselined?: number;
    svFiles?: number;
}

/** Response returned by `svlang/waiveFinding`. */
export interface WaiveResult {
    ok: boolean;
    error?: string;
    waiverFile?: string;
    uri?: string;
    count?: number;
}

/** Response returned by `svlang/updateBaseline`. */
export interface BaselineResult {
    ok: boolean;
    error?: string;
    baselineFile?: string;
    uri?: string;
    baselined?: number;
}

/** Node in the RTL module/interface instantiation tree. */
export interface RtlNode {
    instanceName: string;
    moduleName: string;
    kind: string;
    uri: string;
    range: LspRange;
    definitionUri: string;
    definitionRange: LspRange;
    hasChildren?: boolean;
    children?: RtlNode[];
}

/** Node in the UVM testbench component hierarchy tree. */
export interface UvmNode {
    instanceName: string;
    className: string;
    role: string;
    uri: string;
    range: LspRange;
    definitionUri: string;
    definitionRange: LspRange;
    children: UvmNode[];
}

/** Single driver, load, or declaration hit in a signal trace. */
export interface TraceHit {
    uri: string;
    fileName: string;
    line: number;
    range: LspRange;
    lineText: string;
    container: string;
    kind: string;
}

/** Response returned by `svlang/traceSignal`. */
export interface TraceResult {
    symbol: {
        name: string;
        kind: string;
        detail: string;
        uri: string;
        range: LspRange;
    };
    declarations: TraceHit[];
    drivers: TraceHit[];
    loads: TraceHit[];
}

/** Single lint finding entry within a triage rule group. */
export interface TriageHit {
    uri: string;
    fileName: string;
    line: number;
    column: number;
    range: LspRange;
    message: string;
    severity: string;
    fixable: boolean;
}

/** Rule-level aggregation inside a triage domain group. */
export interface TriageRule {
    rule: string;
    name: string;
    severity: string;
    count: number;
    fixable: number;
    hits: TriageHit[];
}

/** Domain-level aggregation inside a project lint result. */
export interface TriageDomain {
    domain: string;
    count: number;
    rules: TriageRule[];
}

/** Project-wide lint triage result returned by `svlang/lintProject`. */
export interface LintProjectResult {
    ok?: boolean;
    error?: string;
    errors: number;
    warnings: number;
    infos: number;
    waived: number;
    filesChecked: number;
    filesWithFindings?: number;
    root?: string;
    target?: string;
    domains: TriageDomain[];
}

/** Quick-pick entry describing a lint rule preset. */
export interface PresetOption {
    label: string;
    value: string;
    description: string;
}

/** VS Code language IDs owned or indexed by the svlang extension. */
export const SV_LANGUAGES = new Set([
    'systemverilog',
    'verilog',
    'sv-filelist',
    'systemrdl',
    'ipxact',
    'sdc',
    'upf'
]);

/** Virtual URI scheme used for expanded preprocessor macro previews. */
export const MACRO_SCHEME = 'svlang-macro';

/** LSP client document selector covering SystemVerilog and hardware collaterals. */
export const DOCUMENT_SELECTOR = [
    { scheme: 'file', language: 'systemverilog' },
    { scheme: 'file', language: 'verilog' },
    { scheme: 'file', language: 'sv-filelist' },
    { scheme: 'file', language: 'systemrdl' },
    { scheme: 'file', language: 'ipxact' },
    { scheme: 'file', language: 'sdc' },
    { scheme: 'file', language: 'upf' }
];

/**
 * Commands permitted inside hover `MarkdownString` links returned by `svlang lsp`.
 * Scoped explicitly to prevent arbitrary command execution from untrusted hover text.
 */
export const HOVER_TRUSTED_COMMANDS: readonly string[] = [
    'svlang.expandMacro',
    'svlang.traceSignal',
    'svlang.openLocation',
    'svlang.peekLocations',
    'svlang.explainRule'
];

/** All supported lint presets exposed in QuickPick and `package.json`. */
export const PRESETS: readonly PresetOption[] = [
    {
        label: 'Default (Config / Bug-Finding)',
        value: '',
        description: 'Soundness + UVM methodology + performance + security'
    },
    {
        label: 'formal-ready',
        value: 'formal-ready',
        description: 'Pre-FPV formal-readiness pack (SVA-FPV-001..005) and SVA checks'
    },
    {
        label: 'soundness',
        value: 'soundness',
        description: 'Correctness, concurrency, SVA, and type-safety bugs'
    },
    {
        label: 'methodology',
        value: 'methodology',
        description: 'UVM factory, phasing, objections, config_db, and TLM checks'
    },
    {
        label: 'performance',
        value: 'performance',
        description: 'Simulation and elaboration performance checks'
    },
    {
        label: 'style',
        value: 'style',
        description: 'Formatting, naming conventions, and end labels'
    },
    {
        label: 'security',
        value: 'security',
        description: 'Security and unsafe-construct rules'
    },
    {
        label: 'maintainability',
        value: 'maintainability',
        description: 'Complexity, cohesion/coupling, and design smells'
    },
    {
        label: 'advisory',
        value: 'advisory',
        description: 'Opinionated advisory rules'
    },
    {
        label: 'uvm-1800.2',
        value: 'uvm-1800.2',
        description: 'IEEE 1800.2 / UVM migration deprecation checks'
    },
    {
        label: 'reuse',
        value: 'reuse',
        description: 'UVM reuse guidelines (MG-1 through MG-5)'
    },
    {
        label: 'guide',
        value: 'guide',
        description: 'All methodology guideline-tagged rules'
    },
    {
        label: 'all',
        value: 'all',
        description: 'All non-experimental rules (including style, smells, and advisory)'
    }
];

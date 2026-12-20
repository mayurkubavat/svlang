const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const path = require('node:path');
const { test } = require('node:test');
const { buildSync } = require('esbuild');

// Exercise the real command handlers and helpers without activating VS Code or starting a server.
const src = path.resolve(__dirname, '../src');
const bundle = buildSync({
    stdin: {
        contents: `
            export { runUpdateBaseline, runQuickLinterSetup, importSimulatorCommand, runProjectLint, runLintNow } from './commands';
            export { LintTriageProvider } from './views';
            export { mergeQuickFixes } from './quickFixes';
            export { isPathWithinRoot } from './config';
            export { PRESETS, HOVER_TRUSTED_COMMANDS } from './types';
            export {
                setClient as connect,
                getLatestStatus,
                patchLatestStatus,
                scopeHoverTrust,
                registerMacroDoc,
                evictMacroDoc,
                macroDocCount,
                disposeResources
            } from './client';
        `,
        resolveDir: src,
        loader: 'ts'
    },
    platform: 'node',
    format: 'cjs',
    bundle: true,
    write: false,
    external: ['vscode', 'vscode-languageclient/node']
});
const load = new Function('module', 'require', bundle.outputFiles[0].text);
const activeUri = 'file:///demo/top.sv';
const document = { languageId: 'systemverilog', uri: { fsPath: '/demo/top.sv', toString: () => activeUri } };
const clean = { errors: 0, warnings: 0, infos: 0, waived: 0, filesChecked: 2, filesWithFindings: 0, domains: [] };

function kind(value) {
    return { value, contains: other => other.value === value || other.value.startsWith(value + '.') };
}

function session(picks = [], trigger = 'off', legacy = false, opts = {}) {
    const requests = [], updates = [], warnings = [];
    const vscode = {
        EventEmitter: class {
            constructor() { this.disposed = false; }
            fire() {}
            dispose() { this.disposed = true; }
        },
        MarkdownString: class {
            constructor(value, supportThemeIcons) {
                this.value = value ?? '';
                this.supportThemeIcons = Boolean(supportThemeIcons);
            }
        },
        Uri: {
            parse: s => ({ toString: () => s, fsPath: s.replace(/^file:\/\//, '') })
        },
        TreeItem: class { constructor(label) { this.label = label; } },
        TreeItemCollapsibleState: { None: 0 },
        ThemeIcon: class {},
        CodeAction: class { constructor(title, kind) { Object.assign(this, { title, kind }); } },
        CodeActionKind: { QuickFix: kind('quickfix') },
        ConfigurationTarget: { Workspace: 2 },
        ProgressLocation: { Notification: 15 },
        commands: { executeCommand: async () => {} },
        workspace: {
            textDocuments: [],
            workspaceFolders: [{ uri: { fsPath: '/demo' } }],
            getConfiguration: () => ({
                inspect: () => undefined,
                get: (key, fallback) => key === 'lint.trigger' ? trigger : fallback,
                update: async (key, value) => updates.push([key, value])
            })
        },
        window: {
            activeTextEditor: { document },
            withProgress: (_, run) => run(),
            showInputBox: async () => 'vcs top.sv',
            showWarningMessage: async (_, options) => { warnings.push(options ?? _); },
            showQuickPick: async items => {
                const choice = picks.shift();
                if (choice === undefined) return;
                const item = items.find(i => (i.mode ?? i.value) === choice);
                assert.ok(item, `Missing choice: ${choice}`);
                return item;
            }
        }
    };
    const mod = {};
    const mocks = { vscode, 'vscode-languageclient/node': {}, fs: {} };
    load(mod, id => mocks[id] ?? require(id));
    mod.exports.connect({
        initializeResult: { capabilities: { experimental: legacy ? undefined : {
            svlangProjectPreflight: true, svlangAuditPreset: true, svlangAllTargetBaseline: true
        } } },
        async sendRequest(method, params) {
            requests.push([method, params]);
            if (opts.failMethod === method) {
                throw new Error(`simulated failure in ${method}`);
            }
            if (method === 'svlang/initProject') {
                return { ok: false, conflicts: ['/demo/.svlang/project.json'], error: 'project.json already exists' };
            }
            if (method === 'svlang/lintProject') return clean;
        }
    });
    return { ...mod.exports, requests, updates, warnings, docs: vscode.workspace.textDocuments, vscode };
}

for (const trigger of ['off', 'onType', 'onSave']) {
    test(`in-memory audit preserves ${trigger} and uses the preset only for this request`, async () => {
        const s = session(['soundness', 'inMemory'], trigger);
        await s.runQuickLinterSetup({});
        assert.deepEqual(s.updates, []);
        assert.deepEqual(s.requests, [['svlang/lintProject', { activeUri, auditPreset: 'soundness' }]]);
    });
}

test('cancelling either setup step leaves settings and project untouched', async () => {
    for (const picks of [[], ['soundness']]) {
        const s = session(picks);
        await s.runQuickLinterSetup({});
        assert.deepEqual(s.updates, []);
        assert.deepEqual(s.requests, []);
    }
});

for (const mode of ['saveAndAudit', 'saveAndBaseline', 'import']) {
    test(`dismissing the overwrite prompt stops ${mode} before any writes`, async () => {
        const s = session(['soundness', mode]);
        if (mode === 'import') await s.importSimulatorCommand({});
        else await s.runQuickLinterSetup({});
        assert.deepEqual(s.requests.map(([name, p]) => [name, p.overwrite]), [['svlang/initProject', false]]);
        assert.equal(s.warnings[0]?.modal, true);
        assert.match(s.warnings[0].detail, /project\.json/);
        assert.deepEqual(s.updates, []);
    });
}

test('triage distinguishes a stale clean result from a fresh run', () => {
    const { LintTriageProvider } = session();
    const triage = new LintTriageProvider();
    const visible = () => triage.getChildren().map(i => `${i.label} ${i.description ?? ''}`).join(' ');
    triage.setResult(clean, 'soundness');
    assert.match(visible(), /soundness/);
    assert.doesNotMatch(visible(), /changed|stale/i);
    const start = triage.revision;
    triage.markStale();
    assert.match(visible(), /changed|stale/i);
    assert.match(visible(), /rerun/i);
    assert.ok(triage.getChildren().some(item => item.command?.command === 'svlang.rerunProjectLint'));
    triage.setResult(clean, 'soundness', start);
    assert.match(visible(), /changed|stale/i);
    triage.setResult(clean, 'soundness');
    assert.doesNotMatch(visible(), /changed|stale/i);
});

test('triage distinguishes a clean scan from checking no files', () => {
    const { LintTriageProvider } = session();
    const triage = new LintTriageProvider();
    const labels = () => triage.getChildren().map(item => item.label).join(' ');
    triage.setResult(clean);
    assert.match(labels(), /2 files checked.*0 with findings/i);
    triage.setResult({ ...clean, filesChecked: 0 });
    assert.match(labels(), /no files checked/i);
});

const diagnostics = [{ source: 'svlang-lint', code: 'RTL-SYN-005', range: { start: { line: 7 } } }];

test('Explain precedes both inline and project waivers', () => {
    const { mergeQuickFixes } = session();
    const inline = { title: 'Waive RTL-SYN-005 on this line', kind: kind('quickfix'), diagnostics };
    const actions = mergeQuickFixes([inline], document, { diagnostics });
    const explain = actions.findIndex(a => a.command?.command === 'svlang.explainRule');
    assert.ok(explain >= 0);
    assert.ok(explain < actions.indexOf(inline));
    for (const command of ['svlang.waiveFindingLine', 'svlang.waiveRuleFile']) {
        assert.ok(explain < actions.findIndex(a => a.command?.command === command), command);
    }
});

test('source.fixAll returns only the server fix', () => {
    const { mergeQuickFixes } = session();
    const fix = { title: 'Fix all', kind: kind('source.fixAll.svlang') };
    const actions = mergeQuickFixes([fix], document, { diagnostics, only: kind('source.fixAll') });
    assert.deepEqual(actions, [fix]);
});

test('older servers cannot silently persist files, mislabel an audit or replace a baseline', async () => {
    const s = session(['soundness', 'inMemory', 'soundness', 'saveAndAudit'], 'off', true);
    await s.runQuickLinterSetup({});
    await s.runQuickLinterSetup({});
    await s.importSimulatorCommand({});
    await s.runUpdateBaseline({});
    assert.equal(s.warnings.length, 4);
    assert.ok(s.warnings.every(message => message.includes('serverPath')));
    assert.deepEqual(s.requests, []);
    assert.deepEqual(s.updates, []);
});

test('declining a direct baseline replacement sends no request', async () => {
    const s = session();
    await s.runUpdateBaseline({});
    assert.equal(s.warnings[0].modal, true);
    assert.deepEqual(s.requests, []);
});

test('switching repositories clears the one-off preset and ignores late replies', () => {
    const { LintTriageProvider } = session();
    const triage = new LintTriageProvider();
    triage.selectProject('/a');
    triage.setResult({ ...clean, root: '/a', errors: 1 }, 'soundness');
    assert.ok(triage.getChildren().some(row => row.label.includes('1 error · 0 warnings')));
    triage.selectProject('/b');
    triage.setResult({ ...clean, root: '/a' }, 'soundness');
    assert.equal(triage.auditPreset, undefined);
    assert.equal(triage.getChildren()[0].command.command, 'svlang.lintProject');
    triage.setResult({ ...clean, root: '/b' });
    assert.equal(triage.getChildren()[0].tooltip, '/b');
});

test('an unsaved editor in the scanned project prevents a false clean rerun', () => {
    const { LintTriageProvider, docs } = session();
    const triage = new LintTriageProvider();
    docs.push({ ...document, isDirty: true, uri: { ...document.uri, scheme: 'file' } });
    triage.setResult({ ...clean, root: '/elsewhere' });
    assert.doesNotMatch(triage.getChildren()[0].label, /unsaved/i);
    triage.setResult({ ...clean, root: '/demo' });
    assert.match(triage.getChildren()[0].label, /unsaved.*save and rerun/i);
    docs[0].isDirty = false;
    triage.markStale();
    assert.match(triage.getChildren()[0].label, /changed since scan/i);
    triage.setResult({ ...clean, root: '/demo' });
    assert.doesNotMatch(triage.getChildren()[0].label, /unsaved|changed/i);
});

test('isPathWithinRoot rejects sibling directories sharing a string prefix', () => {
    const { isPathWithinRoot } = session();
    assert.equal(isPathWithinRoot('/demo', '/demo/rtl/top.sv'), true);
    assert.equal(isPathWithinRoot('/demo', '/demo'), true);
    assert.equal(isPathWithinRoot('/demo', '/demo-sibling/top.sv'), false);
    assert.equal(isPathWithinRoot('', '/demo/top.sv'), false);
});

test('runLintNow resets linting spinner state even when request throws', async () => {
    const s = session([], 'off', false, { failMethod: 'svlang/lintNow' });
    s.patchLatestStatus({ state: 'ready' });
    await s.runLintNow({});
    assert.equal(s.getLatestStatus().state, 'ready');
    assert.equal(s.warnings.length, 1);
    assert.match(s.warnings[0], /simulated failure/);
});

test('runProjectLint catches server failures without throwing', async () => {
    const s = session([], 'off', false, { failMethod: 'svlang/lintProject' });
    await s.runProjectLint({});
    assert.equal(s.warnings.length, 1);
    assert.match(s.warnings[0], /simulated failure/);
});

test('PRESETS includes security, advisory, and guide presets', () => {
    const { PRESETS } = session();
    const values = new Set(PRESETS.map(p => p.value));
    for (const expected of ['security', 'advisory', 'guide', 'formal-ready', 'all', '']) {
        assert.ok(values.has(expected), `missing preset: ${expected}`);
    }
});

test('scopeHoverTrust restricts isTrusted to explicit svlang command allowlist', () => {
    const { scopeHoverTrust, HOVER_TRUSTED_COMMANDS, vscode } = session();
    const hover = scopeHoverTrust({ contents: [new vscode.MarkdownString('**sig**')] });
    const ms = hover.contents[0];
    assert.notEqual(ms.isTrusted, true);
    assert.deepEqual(ms.isTrusted, { enabledCommands: [...HOVER_TRUSTED_COMMANDS] });
});

test('macro virtual docs are evicted on close and cleared on disposeResources', () => {
    const { registerMacroDoc, evictMacroDoc, macroDocCount, disposeResources } = session();
    const u1 = registerMacroDoc('MY_MAC', '// expanded 1');
    const u2 = registerMacroDoc('MY_MAC', '// expanded 2');
    assert.equal(macroDocCount(), 2);
    assert.equal(evictMacroDoc(u1.toString()), true);
    assert.equal(macroDocCount(), 1);
    disposeResources();
    assert.equal(macroDocCount(), 0);
    assert.equal(evictMacroDoc(u2.toString()), false);
});

test('package.json uses lowercase $(call-incoming) codicon', () => {
    const pkg = readFileSync(path.resolve(__dirname, '../package.json'), 'utf8');
    assert.doesNotMatch(pkg, /\$\(CallIncoming\)/);
    assert.match(pkg, /\$\(call-incoming\)/);
});

/**
 * Explorer View 5: Project-wide Lint Triage (Domain -> Rule -> Findings) provider.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import { isPathWithinRoot, isSvDocument, openRangeCmd } from '../config';
import { LintProjectResult, TriageDomain, TriageHit, TriageRule } from '../types';

/** Top-level domain group item (for example `RTL (4)` or `UVM (2)`). */
export class TriageDomainItem extends vscode.TreeItem {
    /**
     * Construct a lint triage domain group node.
     *
     * @param dom - Domain finding summary.
     */
    constructor(public readonly dom: TriageDomain) {
        super(`${dom.domain} (${dom.count})`, vscode.TreeItemCollapsibleState.Expanded);
        this.iconPath = new vscode.ThemeIcon(dom.domain === 'CMP' ? 'error' : 'folder-active');
    }
}

/** Rule group item nested beneath a triage domain. */
export class TriageRuleItem extends vscode.TreeItem {
    /**
     * Construct a rule-level finding group node.
     *
     * @param rule - Rule finding summary and hit list.
     */
    constructor(public readonly rule: TriageRule) {
        super(`${rule.rule} · ${rule.name}`, vscode.TreeItemCollapsibleState.Collapsed);
        this.description = `${rule.count}${rule.fixable ? ` (${rule.fixable} auto-fixable)` : ''}`;
        const severity = rule.severity.toLowerCase();
        this.iconPath = new vscode.ThemeIcon(severity === 'error' ? 'error' : severity === 'info' ? 'info' : 'warning');
        this.tooltip = `${rule.rule} (${rule.name}) — ${rule.count} finding(s)`;
    }
}

/** Leaf finding item jumping to the exact diagnostic location. */
export class TriageHitItem extends vscode.TreeItem {
    /**
     * Construct a leaf finding node.
     *
     * @param ruleId - Parent rule identifier.
     * @param hit - Finding location and diagnostic text.
     */
    constructor(ruleId: string, hit: TriageHit) {
        super(`${hit.fileName}:${hit.line}`, vscode.TreeItemCollapsibleState.None);
        this.description = hit.message;
        this.tooltip = `[${ruleId}] ${hit.fileName}:${hit.line}:${hit.column} — ${hit.message}`;
        this.iconPath = new vscode.ThemeIcon(hit.fixable ? 'lightbulb-autofix' : 'go-to-file');
        this.command = openRangeCmd(hit.uri, hit.range, 'Jump to Finding');
    }
}

/**
 * TreeDataProvider presenting project-wide lint findings grouped by Domain and Rule,
 * with staleness detection for unsaved buffers and workspace changes.
 */
export class LintTriageProvider implements vscode.TreeDataProvider<vscode.TreeItem>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;
    private current?: LintProjectResult;
    private completedAt = '';
    private stale = false;
    private unsaved = false;
    revision = 0;
    auditPreset?: string;
    private activeRoot?: string;

    /**
     * Switch the active project root, clearing stale results from another repository.
     *
     * @param root - Canonical filesystem root of the active project.
     */
    selectProject(root?: string): void {
        if (this.current && (this.current.root ?? this.activeRoot) !== root) {
            this.current = undefined;
            this.auditPreset = undefined;
            this.emitter.fire();
        }
        this.activeRoot = root;
    }

    /**
     * Mark the displayed project lint result stale after edits, saves, or config changes.
     */
    markStale(): void {
        this.revision++;
        if (this.current && (!this.stale || this.unsaved)) {
            this.stale = true;
            this.unsaved = false;
            this.emitter.fire();
        }
    }

    /**
     * Store a completed project lint scan and refresh the triage tree.
     *
     * Ignores late responses belonging to a previously selected project root.
     *
     * @param res - Project lint summary returned by `svlang/lintProject`.
     * @param auditPreset - Optional one-off preset used for an in-memory audit.
     * @param revision - Provider revision captured before the scan began.
     */
    setResult(res: LintProjectResult, auditPreset?: string, revision = this.revision): void {
        if (res.root && this.activeRoot && res.root !== this.activeRoot) {
            return;
        }
        this.current = res;
        this.auditPreset = auditPreset;
        this.completedAt = new Date().toLocaleTimeString();
        const root = res.root ?? this.activeRoot ?? '';
        this.unsaved = vscode.workspace.textDocuments.some(doc => {
            if (!doc.isDirty || doc.uri.scheme !== 'file' || !isSvDocument(doc)) {
                return false;
            }
            return !root || isPathWithinRoot(root, doc.uri.fsPath);
        });
        this.stale = this.unsaved || revision !== this.revision;
        this.emitter.fire();
    }

    /** Dispose the internal change-event emitter. */
    dispose(): void {
        this.emitter.dispose();
    }

    /** Return `element` directly as its VS Code TreeItem representation. */
    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    /**
     * Return summary rows and domain groups, or nested rules and findings.
     *
     * @param element - Expanded domain or rule node, or `undefined` for roots.
     * @returns Child tree items.
     */
    getChildren(element?: vscode.TreeItem): vscode.TreeItem[] {
        if (element instanceof TriageDomainItem) {
            return element.dom.rules.map(r => new TriageRuleItem(r));
        }
        if (element instanceof TriageRuleItem) {
            const { rule, hits, count } = element.rule;
            const rows: vscode.TreeItem[] = hits.map(h => new TriageHitItem(rule, h));
            if (hits.length < count) {
                rows.push(new vscode.TreeItem(`Showing ${hits.length} of ${count} findings`));
            }
            return rows;
        }
        if (!this.current) {
            const runItem = new vscode.TreeItem('Click ▶ to audit entire project by Domain & Rule');
            runItem.iconPath = new vscode.ThemeIcon('play');
            runItem.command = { command: 'svlang.lintProject', title: 'Lint Entire Project' };
            return [runItem];
        }
        const { errors, warnings, infos, filesChecked, filesWithFindings, waived, target, domains } = this.current;
        const scope = target || (this.current.root && path.basename(this.current.root)) || 'Project';
        const staleLabel = this.unsaved ? 'Unsaved edits · Save and rerun' : 'Changed since scan · Rerun';
        const run = new vscode.TreeItem(this.stale ? staleLabel : `${scope} · Rerun`);
        run.iconPath = new vscode.ThemeIcon(this.stale ? 'history' : 'refresh');
        run.description = [this.stale ? scope : '', this.auditPreset, this.completedAt].filter(Boolean).join(' · ');
        run.command = { command: 'svlang.rerunProjectLint', title: 'Rerun project lint' };
        run.tooltip = this.current.root;
        const count = (n: number, noun: string) => `${n} ${noun}${n === 1 ? '' : 's'}`;
        const summary = new vscode.TreeItem(
            `${count(errors, 'error')} · ${count(warnings, 'warning')}${infos ? ` · ${infos} info` : ''}`
        );
        summary.description = waived ? `${waived} waived/baselined` : undefined;
        summary.iconPath = new vscode.ThemeIcon(
            errors ? 'error' : warnings ? 'warning' : infos || this.stale || !filesChecked ? 'info' : 'pass'
        );
        const coverage = new vscode.TreeItem(
            filesWithFindings === undefined
                ? `${count(filesChecked, 'file')} with findings`
                : !filesChecked
                    ? 'No files checked'
                    : `${count(filesChecked, 'file')} checked · ${filesWithFindings} with findings`
        );
        return [run, coverage, summary, ...domains.map(d => new TriageDomainItem(d))];
    }
}

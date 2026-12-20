/**
 * Explorer View 4: Signal Trace (Drivers, Loads, and Declarations) provider.
 */

import * as vscode from 'vscode';
import { openRangeCmd } from '../config';
import { TraceHit, TraceResult } from '../types';

/** Collapsible group node for Drivers, Loads, or Declarations in Signal Trace. */
export class TraceGroupItem extends vscode.TreeItem {
    /**
     * Construct a trace category group item.
     *
     * @param label - Group label (for example `"Drivers / Writes"`).
     * @param icon - Codicon identifier.
     * @param hits - Reference hits inside this category.
     */
    constructor(
        label: string,
        icon: string,
        public readonly hits: TraceHit[]
    ) {
        super(
            `${label} (${hits.length})`,
            hits.length ? vscode.TreeItemCollapsibleState.Expanded : vscode.TreeItemCollapsibleState.Collapsed
        );
        this.iconPath = new vscode.ThemeIcon(icon);
    }
}

/** Leaf tree item jumping to one driver, load, or declaration reference. */
export class TraceHitItem extends vscode.TreeItem {
    /**
     * Construct a single signal trace hit node.
     *
     * @param hit - Reference hit payload returned by `svlang/traceSignal`.
     */
    constructor(hit: TraceHit) {
        super(`${hit.fileName}:${hit.line}`, vscode.TreeItemCollapsibleState.None);
        this.description = hit.lineText;
        this.tooltip = `${hit.container ? `${hit.container} — ` : ''}${hit.lineText}`;
        this.iconPath = new vscode.ThemeIcon(
            hit.kind === 'driver' || hit.kind === 'initializer'
                ? 'arrow-right'
                : hit.kind === 'declaration'
                    ? 'symbol-variable'
                    : 'arrow-left'
        );
        this.command = openRangeCmd(hit.uri, hit.range, 'Jump to Reference');
    }
}

/** TreeDataProvider displaying drivers, loads, and declarations for a traced signal. */
export class SignalTraceProvider implements vscode.TreeDataProvider<vscode.TreeItem>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;
    private current?: TraceResult;

    /**
     * Replace the displayed signal trace result and refresh the tree view.
     *
     * @param trace - Latest signal trace payload, or `undefined` to clear.
     */
    setTrace(trace: TraceResult | undefined): void {
        this.current = trace;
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
     * Return trace header and category groups, or hits under an expanded group.
     *
     * @param element - Expanded group item, or `undefined` for roots.
     * @returns Child tree items.
     */
    getChildren(element?: vscode.TreeItem): vscode.TreeItem[] {
        if (element instanceof TraceGroupItem) {
            return element.hits.map(h => new TraceHitItem(h));
        }
        if (!this.current) {
            const hint = new vscode.TreeItem('Right-click a signal -> Trace Signal Drivers & Loads');
            hint.iconPath = new vscode.ThemeIcon('search');
            return [hint];
        }
        const header = new vscode.TreeItem(
            `${this.current.symbol.name} (${this.current.symbol.kind})`,
            vscode.TreeItemCollapsibleState.None
        );
        header.description = this.current.symbol.detail;
        header.iconPath = new vscode.ThemeIcon('symbol-field');
        header.command = openRangeCmd(this.current.symbol.uri, this.current.symbol.range, 'Go to Declaration');
        return [
            header,
            new TraceGroupItem('Drivers / Writes', 'arrow-right', this.current.drivers),
            new TraceGroupItem('Loads / Reads', 'arrow-left', this.current.loads),
            new TraceGroupItem('Declarations', 'symbol-variable', this.current.declarations)
        ];
    }
}

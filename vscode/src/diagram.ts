import * as vscode from "vscode";
import { LanguageClient } from "vscode-languageclient/node";

// `LazyVerilog: Diagram of Current File`: the server draws, this file shows the
// text in a read-only document.  F12 on a block goes to the source.

const SCHEME = "lazyverilog-diagram";

interface Region {
  name: string;
  row: number;
  endRow: number;
  line: number; // 1-based
  endLine: number;
  defUri?: string;
  defLine?: number;
  defCol?: number;
}

interface Diagram {
  pending?: boolean;
  lines: string[];
  modules: Region[];
  blocks: Region[];
}

/// The diagram document of a source file; the source is in its query.
function diagramUri(source: vscode.Uri, full: boolean): vscode.Uri {
  const name = source.path.slice(source.path.lastIndexOf("/") + 1);
  return vscode.Uri.from({
    scheme: SCHEME,
    path: `/${name}${full ? " (full)" : ""}.diagram`,
    query: JSON.stringify({ source: source.toString(), full }),
  });
}

function sourceOf(uri: vscode.Uri): { source: vscode.Uri; full: boolean } {
  const { source, full } = JSON.parse(uri.query) as {
    source: string;
    full: boolean;
  };
  return { source: vscode.Uri.parse(source), full };
}

const regionAt = (regions: Region[], row: number): Region | undefined =>
  regions.find((region) => row >= region.row && row <= region.endRow);

class DiagramProvider
  implements vscode.TextDocumentContentProvider, vscode.DefinitionProvider
{
  private readonly changed = new vscode.EventEmitter<vscode.Uri>();
  readonly onDidChange = this.changed.event;
  private readonly shown = new Map<string, Diagram>();

  constructor(private readonly client: LanguageClient) {}

  get(uri: vscode.Uri): Diagram | undefined {
    return this.shown.get(uri.toString());
  }

  forget(uri: vscode.Uri): void {
    this.shown.delete(uri.toString());
  }

  /// Asks the server; false when there is nothing to show.
  async load(uri: vscode.Uri): Promise<boolean> {
    const { source, full } = sourceOf(uri);
    const width = vscode.workspace
      .getConfiguration("lazyverilog")
      .get<number>("diagramWidth", 120);
    // The server answers `pending` while it parses the newest text.
    for (let tries = 0; tries < 50; ++tries) {
      const result = (await this.client.sendRequest("workspace/executeCommand", {
        command: "lazyverilog.diagram",
        arguments: [
          this.client.code2ProtocolConverter.asUri(source),
          Math.floor(width),
          full ? 1 : 0,
        ],
      })) as Diagram | null;
      if (!result) return false;
      if (!result.pending) {
        this.shown.set(uri.toString(), result);
        this.changed.fire(uri);
        return true;
      }
      await new Promise((resolve) => setTimeout(resolve, 200));
    }
    throw new Error("the file is still being parsed; try again");
  }

  provideTextDocumentContent(uri: vscode.Uri): string {
    return this.get(uri)?.lines.join("\n") ?? "Run the command again to draw.";
  }

  /// The place in the source of the block, and the module it instantiates.
  provideDefinition(
    document: vscode.TextDocument,
    position: vscode.Position,
  ): vscode.Location[] {
    const diagram = this.get(document.uri);
    if (!diagram) return [];
    const block = regionAt(diagram.blocks, position.line);
    const region = block ?? regionAt(diagram.modules, position.line);
    if (!region) return [];
    const at = (uri: vscode.Uri, line: number, col: number) =>
      new vscode.Location(uri, new vscode.Position(Math.max(line - 1, 0), col));
    const out = [at(sourceOf(document.uri).source, region.line, 0)];
    if (block?.defUri)
      out.push(
        at(vscode.Uri.parse(block.defUri), block.defLine ?? 1, block.defCol ?? 0),
      );
    return out;
  }
}

export function registerDiagram(
  context: vscode.ExtensionContext,
  client: LanguageClient,
): void {
  const provider = new DiagramProvider(client);

  const show = async (full: boolean): Promise<void> => {
    const editor = vscode.window.activeTextEditor;
    if (!editor) {
      void vscode.window.showWarningMessage("[LazyVerilog] No active editor");
      return;
    }
    // Run again in the diagram: draw the same file again.
    const inDiagram = editor.document.uri.scheme === SCHEME;
    const source = inDiagram
      ? sourceOf(editor.document.uri).source
      : editor.document.uri;
    const uri = diagramUri(source, full);
    try {
      if (!(await provider.load(uri))) {
        void vscode.window.showWarningMessage(
          "[LazyVerilog] Diagram: nothing to draw for this file",
        );
        return;
      }
    } catch (e) {
      void vscode.window.showErrorMessage(
        `[LazyVerilog] Diagram: ${(e as Error).message}`,
      );
      return;
    }
    const line = editor.selection.active.line + 1;
    const document = await vscode.workspace.openTextDocument(uri);
    const view = await vscode.window.showTextDocument(document, {
      viewColumn: inDiagram ? editor.viewColumn : vscode.ViewColumn.Beside,
      preview: true,
    });
    if (inDiagram) return;
    const module = provider
      .get(uri)
      ?.modules.find((region) => line >= region.line && line <= region.endLine);
    if (module) {
      const at = new vscode.Position(module.row, 0);
      view.selection = new vscode.Selection(at, at);
      view.revealRange(
        new vscode.Range(at, at),
        vscode.TextEditorRevealType.AtTop,
      );
    }
  };

  context.subscriptions.push(
    vscode.workspace.registerTextDocumentContentProvider(SCHEME, provider),
    vscode.languages.registerDefinitionProvider({ scheme: SCHEME }, provider),
    vscode.workspace.onDidCloseTextDocument((document) => {
      if (document.uri.scheme === SCHEME) provider.forget(document.uri);
    }),
    vscode.commands.registerCommand("lazyverilog.diagram", () => show(false)),
    vscode.commands.registerCommand("lazyverilog.diagramFull", () => show(true)),
  );
}

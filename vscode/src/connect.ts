import * as vscode from "vscode";
import {
  LanguageClient,
  WorkspaceEdit as LspWorkspaceEdit,
} from "vscode-languageclient/node";

// ---------------------------------------------------------------------------
// Server response types
// ---------------------------------------------------------------------------

interface PortInfo {
  name: string;
  direction?: string;
  type?: string;
}

interface HierarchyNode {
  hierarchical_path: string;
  inst_name: string;
  module_name: string;
}

interface ConnectModuleResult {
  ports: PortInfo[];
  instances: HierarchyNode[];
}

interface Boundary {
  hierarchical_path: string;
  module_name: string;
  ports: PortInfo[];
}

interface ConnectRouteResult {
  source: Boundary[];
  dest: Boundary[];
}

interface ConnectPreview {
  wire_name?: string;
  wire_type?: string;
  lca_module?: string;
  edits?: { file?: string; line?: number; description?: string; is_warning?: boolean }[];
  warnings?: string[];
  error?: string;
}


interface LspTextEditLike {
  range?: {
    start?: { line?: number; character?: number };
    end?: { line?: number; character?: number };
  };
  newText?: string;
}

function asNonNegativeInteger(value: unknown, field: string): number {
  // LSP positions are zero-based UTF-16 line/character pairs.  A malformed
  // server response should be rejected before it reaches VS Code's native edit
  // application path; otherwise an invalid Range can make the editor unstable
  // and, on some Electron builds, can crash the renderer/main process instead
  // of surfacing a normal JavaScript exception.
  if (!Number.isInteger(value) || (value as number) < 0) {
    throw new Error(`invalid ${field}: expected a non-negative integer`);
  }
  return value as number;
}

function positionFromLspStrict(
  pos: { line?: number; character?: number } | undefined,
  context: string,
): vscode.Position {
  if (!pos) {
    throw new Error(`invalid ${context}: missing position`);
  }
  return new vscode.Position(
    asNonNegativeInteger(pos.line, `${context}.line`),
    asNonNegativeInteger(pos.character, `${context}.character`),
  );
}

function rangeFromLspStrict(edit: LspTextEditLike, context: string): vscode.Range {
  if (!edit.range) {
    throw new Error(`invalid ${context}: missing range`);
  }
  const range = new vscode.Range(
    positionFromLspStrict(edit.range.start, `${context}.range.start`),
    positionFromLspStrict(edit.range.end, `${context}.range.end`),
  );
  if (range.start.isAfter(range.end)) {
    throw new Error(`invalid ${context}: range start is after range end`);
  }
  return range;
}

function offsetAtStrict(
  document: vscode.TextDocument,
  position: vscode.Position,
  context: string,
): number {
  // VS Code accepts an EOF position at (lineCount, 0), but lineAt(lineCount) is
  // invalid.  Handle that single EOF spelling explicitly, then validate regular
  // line/character bounds without clamping.  Clamping would hide a server bug and
  // could apply a Connect edit to the wrong place.
  if (position.line === document.lineCount && position.character === 0) {
    return document.getText().length;
  }
  if (position.line >= document.lineCount) {
    throw new Error(
      `invalid ${context}: line ${position.line} is outside document with ${document.lineCount} line(s)`,
    );
  }

  const line = document.lineAt(position.line);
  if (position.character > line.text.length) {
    throw new Error(
      `invalid ${context}: character ${position.character} is outside line ${position.line} with ${line.text.length} UTF-16 code unit(s)`,
    );
  }
  return document.offsetAt(position);
}

async function connectWorkspaceEditFromChanges(
  result: LspWorkspaceEdit & { changes?: unknown },
): Promise<vscode.WorkspaceEdit | undefined> {
  const changes = result.changes as Record<string, unknown> | undefined;
  if (!changes) return undefined;

  const workspaceEdit = new vscode.WorkspaceEdit();

  for (const [uriText, rawTextEdits] of Object.entries(changes)) {
    if (!Array.isArray(rawTextEdits)) {
      throw new Error(`invalid changes for ${uriText}: expected an array of TextEdit objects`);
    }

    const uri = vscode.Uri.parse(uriText);

    // Open the document before building the WorkspaceEdit so range validation is
    // performed against the exact file contents VS Code will edit.  This is
    // especially important for Connect because the server can edit closed files
    // from the filelist in addition to the active buffer.
    const document = await vscode.workspace.openTextDocument(uri);

    const edits = rawTextEdits.map((raw, index) => {
      const textEdit = raw as LspTextEditLike;
      const context = `${uriText} edit #${index + 1}`;
      const range = rangeFromLspStrict(textEdit, context);
      const startOffset = offsetAtStrict(document, range.start, `${context}.range.start`);
      const endOffset = offsetAtStrict(document, range.end, `${context}.range.end`);
      if (textEdit.newText !== undefined && typeof textEdit.newText !== "string") {
        throw new Error(`invalid ${context}: newText must be a string`);
      }
      return {
        range,
        newText: textEdit.newText ?? "",
        startOffset,
        endOffset,
        context,
        originalIndex: index,
      };
    });

    // LSP requires same-document TextEdits to be non-overlapping.  Detecting
    // overlaps here gives a controlled LazyVerilog error instead of handing an
    // ambiguous edit set to VS Code.  Adjacent edits and multiple zero-length
    // insertions at the same offset are allowed; same-position insert order is
    // inherently ambiguous in LSP, so keep the server order for those ties.
    const byStart = [...edits].sort((a, b) =>
      a.startOffset - b.startOffset ||
      a.endOffset - b.endOffset ||
      a.originalIndex - b.originalIndex,
    );
    for (let i = 1; i < byStart.length; ++i) {
      if (byStart[i].startOffset < byStart[i - 1].endOffset) {
        throw new Error(
          `overlapping Connect edits in ${uriText}: ${byStart[i - 1].context} overlaps ${byStart[i].context}`,
        );
      }
    }

    workspaceEdit.set(
      uri,
      // Feed VS Code a stable, ascending edit list.  The server currently emits
      // Connect edits in descending order to be robust for sequential clients,
      // but the VS Code WorkspaceEdit API is happier when all edits for a file
      // are normalized before they cross into the editor's native bulk-edit path.
      byStart.map((e) => vscode.TextEdit.replace(e.range, e.newText)),
    );
  }

  return workspaceEdit;
}

// ---------------------------------------------------------------------------
// Server commands and pickers
// ---------------------------------------------------------------------------

// What the server answers, or undefined once what went wrong has been shown.
async function execute<T>(
  client: LanguageClient,
  command: string,
  args: unknown[],
): Promise<T | undefined> {
  let message = "no data";
  try {
    const result = (await client.sendRequest("workspace/executeCommand", {
      command: `lazyverilog.${command}`,
      arguments: args,
    })) as (T & { error?: string }) | null;
    if (result && !result.error) return result;
    message = result?.error ?? message;
  } catch (e) {
    message = (e as Error).message;
  }
  void vscode.window.showErrorMessage(`[LazyVerilog] Connect: ${message}`);
  return undefined;
}

async function pickInstance(
  module: string,
  instances: HierarchyNode[],
): Promise<HierarchyNode | undefined> {
  if (instances.length === 1) return instances[0];
  const items = instances.map((node) => ({
    label: node.inst_name,
    description: node.hierarchical_path,
    node,
  }));
  const picked = await vscode.window.showQuickPick(items, {
    placeHolder: `Select ${module} instance`,
  });
  return picked?.node;
}

function portNames(ports: PortInfo[], direction: string): string[] {
  return ports
    .filter((p) => p.direction === direction)
    .map((p) => p.name)
    .sort();
}

// ---------------------------------------------------------------------------
// Pick from candidates or type a custom name
// ---------------------------------------------------------------------------

const CUSTOM_LABEL = "$(edit) Type a new name…";

async function pickOrType(
  prompt: string,
  candidates: string[],
  defaultVal = "",
): Promise<string | undefined> {
  if (candidates.length > 0) {
    const items = [...candidates, CUSTOM_LABEL];
    const picked = await vscode.window.showQuickPick(items, { placeHolder: prompt });
    if (!picked) return undefined;
    if (picked === CUSTOM_LABEL) {
      return vscode.window.showInputBox({ prompt, value: defaultVal });
    }
    return picked;
  }
  return vscode.window.showInputBox({ prompt, value: defaultVal });
}

// ---------------------------------------------------------------------------
// Main connect wizard
// ---------------------------------------------------------------------------

async function connectFlow(
  client: LanguageClient,
  uri: string,
  module1: string,
  module2: string,
): Promise<void> {

  // Step 1: the ports and the instances of both modules
  const info1 = await execute<ConnectModuleResult>(client, "connectModule", [uri, module1]);
  if (!info1) return;
  const info2 = await execute<ConnectModuleResult>(client, "connectModule", [uri, module2]);
  if (!info2) return;

  // Steps 2, 3: the source instance and its port
  const inst1 = await pickInstance(module1, info1.instances);
  if (!inst1) return;
  const port1Name = await pickOrType(
    `Source output port of ${module1}:`,
    portNames(info1.ports, "output"),
  );
  if (!port1Name) return;

  // Steps 4, 5: the destination instance and its port
  const inst2 = await pickInstance(module2, info2.instances);
  if (!inst2) return;
  const port2Name = await pickOrType(
    `Destination input port of ${module2}:`,
    portNames(info2.ports, "input"),
  );
  if (!port2Name) return;

  // Step 6: wire name
  const connectRoute = `${inst1.hierarchical_path}.${port1Name} -> ${inst2.hierarchical_path}.${port2Name}`;
  const wireName = await vscode.window.showInputBox({
    prompt: `Wire name at common root  [${connectRoute}]`,
  });
  if (!wireName) return;

  // Step 7: a port of each instance between the ends, asked from source to
  // destination.  The server lists them, and takes the names, from the ends up.
  const route = await execute<ConnectRouteResult>(client, "connectRoute", [
    uri,
    inst1.hierarchical_path,
    inst2.hierarchical_path,
  ]);
  if (!route) return;

  const sourcePorts: string[] = [];
  for (const boundary of route.source) {
    const name = await pickOrType(
      `Output port on ${boundary.hierarchical_path} [${boundary.module_name}] to export ${port1Name}:`,
      portNames(boundary.ports, "output"),
      port1Name,
    );
    if (!name) return;
    sourcePorts.push(name);
  }
  const destPorts: string[] = [];
  for (const boundary of [...route.dest].reverse()) {
    const name = await pickOrType(
      `Input port on ${boundary.hierarchical_path} [${boundary.module_name}] to import ${port2Name}:`,
      portNames(boundary.ports, "input"),
      port2Name,
    );
    if (!name) return;
    destPorts.unshift(name);
  }

  // Step 8: preview
  const applyArgs = [
    uri,
    inst1.hierarchical_path,
    port1Name,
    inst2.hierarchical_path,
    port2Name,
    wireName,
    sourcePorts.join("\n"),
    destPorts.join("\n"),
  ];
  const preview = await execute<ConnectPreview>(client, "connectApplyPreview", applyArgs);
  if (!preview) return;

  const editLines = (preview.edits ?? []).map(
    (e) =>
      `${e.is_warning ? "⚠ " : "✓ "}${e.file ?? ""}:${e.line ?? 0}  ${e.description ?? ""}`,
  );
  const warningLines = (preview.warnings ?? []).map((w) => `⚠ ${w}`);
  const detailLines = [...editLines, ...warningLines];
  const MAX_PREVIEW_LINES = 40;
  const shownDetailLines = detailLines.slice(0, MAX_PREVIEW_LINES);
  if (detailLines.length > shownDetailLines.length) {
    shownDetailLines.push(
      `… ${detailLines.length - shownDetailLines.length} more change(s) omitted from this dialog`,
    );
  }

  const previewLines: string[] = [
    `Connect: ${preview.wire_type ?? ""} ${preview.wire_name ?? ""}  (wire at ${preview.lca_module ?? ""})`,
    "",
    ...shownDetailLines,
  ];


  let vsEdit: vscode.WorkspaceEdit | undefined;

  // Step 9a: ask the server for the concrete edit before showing the final
  // confirmation.  The previous implementation used a modal
  // showInformationMessage here; the crash log stopped immediately after
  // "connect preview received", which means Code OSS likely crashed while
  // closing that native modal dialog, before the extension asked for/applied the
  // edit.  Prefetching and validating the edit first gives us useful diagnostics
  // in /tmp/lazyverilog-vscode-connect.log even if the UI crashes later.
  try {
    const result = (await client.sendRequest("workspace/executeCommand", {
      command: "lazyverilog.connectApply",
      arguments: applyArgs,
    })) as (LspWorkspaceEdit & { error?: string; changes?: unknown }) | null;
    if (result?.error) {
      void vscode.window.showErrorMessage(`[LazyVerilog] Connect: ${result.error}`);
      return;
    }
    if (!result) {
      void vscode.window.showErrorMessage("[LazyVerilog] Connect apply: server returned no edit");
      return;
    }


    // Connect's server response is a simple WorkspaceEdit.changes map. Apply it
    // directly instead of routing through vscode-languageclient's generic
    // protocol converter; this keeps the Connect path small and lets us validate
    // ranges before they reach VS Code's native bulk-edit code.
    vsEdit = await connectWorkspaceEditFromChanges(result);
    if (!vsEdit) {
      void vscode.window.showErrorMessage(
        "[LazyVerilog] Connect apply: server returned unsupported edit shape",
      );
      return;
    }
  } catch (e) {
    void vscode.window.showErrorMessage(
      `[LazyVerilog] Connect apply: ${(e as Error).message}`,
    );
    return;
  }

  // Step 9b: use QuickPick instead of a modal information dialog.  This avoids
  // the native modal path that appears to crash Code OSS/Electron on the user's
  // Wayland setup, while still requiring an explicit Apply confirmation.
  type ConfirmItem = vscode.QuickPickItem & { action: "apply" | "cancel" };
  const confirmItems: ConfirmItem[] = [
    {
      label: "$(check) Apply",
      description: `${preview.edits?.length ?? 0} edit(s), ${preview.warnings?.length ?? 0} warning(s)`,
      detail: previewLines.join("\n"),
      action: "apply",
    },
    {
      label: "$(close) Cancel",
      description: "Do not modify files",
      action: "cancel",
    },
  ];

  const answer = await vscode.window.showQuickPick(confirmItems, {
    placeHolder: `Connect ${inst1.hierarchical_path}.${port1Name} -> ${inst2.hierarchical_path}.${port2Name}`,
    matchOnDescription: true,
    matchOnDetail: true,
    ignoreFocusOut: true,
  });
  if (answer?.action !== "apply") {
    return;
  }

  // Step 9c: apply the already validated edit.
  try {
    const applied = await vscode.workspace.applyEdit(vsEdit);
    if (!applied) {
      void vscode.window.showErrorMessage(
        "[LazyVerilog] Connect apply: VS Code rejected the workspace edit",
      );
    }
  } catch (e) {
    void vscode.window.showErrorMessage(
      `[LazyVerilog] Connect apply: ${(e as Error).message}`,
    );
  }
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

export function registerConnect(
  context: vscode.ExtensionContext,
  client: LanguageClient,
): void {
  context.subscriptions.push(
    vscode.commands.registerCommand("lazyverilog.connect", async () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor) {
        void vscode.window.showErrorMessage("[LazyVerilog] Connect: no active file");
        return;
      }
      const module1 = await vscode.window.showInputBox({
        prompt: "Source module name",
        placeHolder: "e.g. cpu",
      });
      if (!module1) return;
      const module2 = await vscode.window.showInputBox({
        prompt: "Destination module name",
        placeHolder: "e.g. bus",
      });
      if (!module2) return;
      const uri = editor.document.uri.toString();
      await connectFlow(client, uri, module1, module2);
    }),
  );
}

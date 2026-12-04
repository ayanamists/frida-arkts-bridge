import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { test } from 'vitest';

function createStubParser(dir: string) {
  const parserFile = path.join(dir, 'stub-ts.cjs');
  writeFileSync(
    parserFile,
    `
    const SyntaxKind = {
      ClassDeclaration: 1,
      StructDeclaration: 2,
      DeclareKeyword: 3,
      ExportKeyword: 4,
      DefaultKeyword: 5,
      Decorator: 6
    };
    const ScriptTarget = { Latest: 99 };
    const ScriptKind = { ETS: 8, TS: 3 };
    function createSourceFile(file, text) {
      const statements = [];
      const parseDiagnostics = [];
      const re = /((?:@\\w+(?:\\([^)]*\\))?\\s*)*)(export\\s+)?(default\\s+)?(declare\\s+)?(class|struct)\\s+(\\w+)\\s*\\{([\\s\\S]*?)\\n\\}/g;
      let match;
      while ((match = re.exec(text)) !== null) {
        const [, decs, exp, def, decl, kind, name] = match;
        const modifiers = [];
        for (const d of (decs || '').matchAll(/@(\\w+)/g)) {
          modifiers.push({ kind: SyntaxKind.Decorator, expression: { getText: () => d[1] } });
        }
        if (exp) modifiers.push({ kind: SyntaxKind.ExportKeyword });
        if (def) modifiers.push({ kind: SyntaxKind.DefaultKeyword });
        if (decl) modifiers.push({ kind: SyntaxKind.DeclareKeyword });
        const start = match.index;
        const end = match.index + match[0].length;
        statements.push({
          kind: kind === 'struct' ? SyntaxKind.StructDeclaration : SyntaxKind.ClassDeclaration,
          name: { text: name },
          modifiers,
          pos: start,
          end
        });
        if (kind === 'struct' && match[7].includes('Column(')) {
          // Simulate ArkUI build() DSL diagnostic inside StructDeclaration body.
          parseDiagnostics.push({ start: start + match[0].indexOf('Column('), messageText: "';' expected." });
        }
      }
      if (text.includes('SYNTAX_ERROR_OUTSIDE')) {
        parseDiagnostics.push({ start: text.indexOf('SYNTAX_ERROR_OUTSIDE'), messageText: 'Unexpected token' });
      }
      return { statements, parseDiagnostics };
    }
    module.exports = {
      SyntaxKind,
      ScriptTarget,
      ScriptKind,
      createSourceFile,
      isClassDeclaration: node => node.kind === SyntaxKind.ClassDeclaration,
      isStructDeclaration: node => node.kind === SyntaxKind.StructDeclaration,
      isDecorator: node => node.kind === SyntaxKind.Decorator,
      flattenDiagnosticMessageText: msg => String(msg)
    };
  `,
  );
  return parserFile;
}

test('prepare-type-catalog indexes classes and @Component structs while deferring @Entry structs', () => {
  const tmp = mkdtempSync(path.join(os.tmpdir(), 'arkts-catalog-'));
  try {
    const parser = createStubParser(tmp);
    const sourceDir = path.join(tmp, 'fixtures-src');
    const targetDir = path.join(tmp, 'ets', 'fixtures');
    const modelDir = path.join(tmp, 'ets', 'model');
    const compDir = path.join(tmp, 'ets', 'components');
    const manifestFile = path.join(tmp, 'manifest.json');
    mkdirSync(sourceDir, { recursive: true });
    mkdirSync(modelDir, { recursive: true });
    mkdirSync(compDir, { recursive: true });

    writeFileSync(
      path.join(sourceDir, 'PrivateFixture.ets'),
      `
class HiddenFixture {
  val(): number { return 1; }
}
@Component
struct StagedWidget {
  build() {
    Column() {}
  }
}
declare class AmbientOnly {
  x(): void;
}
`,
    );
    writeFileSync(
      path.join(modelDir, 'Store.ets'),
      `
export class PublicModel {
  id: string = '1';
}
class InternalHelper {
  help(): void {}
}
export default class DefaultStore {
  ok: boolean = true;
}
`,
    );
    writeFileSync(
      path.join(compDir, 'Cards.ets'),
      `
@Component
export struct TaskCard {
  build() {
    Column() {}
  }
}
@Entry
@Component
export struct MainPage {
  build() {
    Column() {}
  }
}
`,
    );

    const script = path.resolve(import.meta.dirname, '../tools/prepare-type-catalog.cjs');
    execFileSync(process.execPath, [
      script,
      parser,
      sourceDir,
      targetDir,
      modelDir,
      '--business',
      compDir,
      '--module',
      'entry',
      '--manifest',
      manifestFile,
    ]);

    const generated = readFileSync(path.join(targetDir, 'GeneratedTypes.ets'), 'utf8');
    const staged = readFileSync(path.join(targetDir, 'PrivateFixture.ets'), 'utf8');
    const manifest: {
      indexed: { name: string; kind: string }[];
      skipped: { name: string; reason: string }[];
    } = JSON.parse(readFileSync(manifestFile, 'utf8'));

    assert.match(
      staged,
      /registerHeapType\(\{"name":"HiddenFixture","module":"entry","file":"ets\/fixtures\/PrivateFixture\.ets"\}, HiddenFixture\)/,
    );
    assert.match(
      staged,
      /registerHeapType\(\{"name":"StagedWidget","module":"entry","file":"ets\/fixtures\/PrivateFixture\.ets"\}, StagedWidget\)/,
    );
    assert.doesNotMatch(staged, /registerHeapType.*AmbientOnly/);

    assert.match(
      generated,
      /registerHeapType\(\{"name":"PublicModel","module":"entry","file":"ets\/model\/Store\.ets"\}, AppClass0\)/,
    );
    assert.match(
      generated,
      /registerHeapType\(\{"name":"DefaultStore","module":"entry","file":"ets\/model\/Store\.ets"\}, AppClass1\)/,
    );
    assert.match(
      generated,
      /registerHeapType\(\{"name":"TaskCard","module":"entry","file":"ets\/components\/Cards\.ets"\}, AppClass2\)/,
    );
    assert.doesNotMatch(generated, /MainPage/);
    assert.doesNotMatch(generated, /InternalHelper/);

    assert.ok(manifest.indexed.some((i) => i.name === 'TaskCard' && i.kind === 'struct'));
    assert.ok(manifest.indexed.some((i) => i.name === 'StagedWidget' && i.kind === 'struct'));
    assert.ok(manifest.skipped.some((s) => s.name === 'MainPage' && s.reason === 'entry-struct-deferred'));
    assert.ok(manifest.skipped.some((s) => s.name === 'InternalHelper' && s.reason === 'not-exported'));

    // Real syntax errors outside structs must still fail.
    writeFileSync(path.join(modelDir, 'Broken.ets'), 'SYNTAX_ERROR_OUTSIDE\n');
    assert.throws(() =>
      execFileSync(process.execPath, [script, parser, sourceDir, targetDir, modelDir], { stdio: 'pipe' }),
    );
  } finally {
    rmSync(tmp, { recursive: true, force: true });
  }
});

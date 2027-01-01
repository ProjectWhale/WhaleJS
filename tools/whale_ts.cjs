// Optional build-time bridge. No user code is executed, even to collect types.
"use strict";
const path = require("node:path");
const fs = require("node:fs");
const {createRequire} = require("node:module");
const {pathToFileURL} = require("node:url");

// Only bounded, homogeneous runtime categories are useful for JIT warmup.
// The checker performs the actual alias, mapped and conditional type reduction.
async function collectHints(ts, source, checker, ast = ts) {
    const F = ts.TypeFlags;
    const root = {params: [], variables: new Map()};
    const scopes = new Map([[null, root]]);
    async function category(type, depth = 0) {
        if (!type || depth > 12) return "unknown";
        if (type.flags & F.NumberLike) return "number";
        if (type.flags & F.StringLike) return "string";
        if (type.flags & F.BooleanLike) return "boolean";
        if (type.flags & F.BigIntLike) return "bigint";
        if (type.flags & (F.Object | F.NonPrimitive)) return "object";
        if (type.flags & F.Union) {
            const [head, ...rest] = type.getTypes ? await type.getTypes() : type.types;
            const first = await category(head, depth + 1);
            for (const t of rest)
                if (await category(t, depth + 1) !== first) return "unknown";
            return first;
        }
        if (type.flags & F.TypeParameter)
            return category(await checker.getBaseConstraintOfType(type), depth + 1);
        return "unknown";
    }
    function functionScope(node) {
        // Anonymous bodies and special methods must never contribute their
        // locals to the enclosing function.
        if (!(ast.isFunctionDeclaration(node) || ast.isMethodDeclaration(node)
              || ast.isFunctionExpression(node) || ast.isArrowFunction(node))) return null;
        let id = node.name;
        if (!id && (ast.isVariableDeclaration(node.parent)
                 || ast.isPropertyAssignment(node.parent)))
            id = node.parent.name;
        if (!id) return null;
        // A quoted property can collide with an identifier in another class.
        // Only simple identifiers are eligible for hints.
        if (ast.isComputedPropertyName(id)) {
            if (!ast.isStringLiteral(id.expression)) return null;
            id = id.expression;
        }
        if (ast.isStringLiteral(id) || (ast.isIdentifier(id) && scopes.has(id.text))) {
            scopes.set(id.text, null);
            return null;
        }
        if (!ast.isIdentifier(id)) return null;
        const scope = {params: node.parameters, variables: new Map()};
        for (const p of scope.params)
            if (ast.isIdentifier(p.name)) scope.variables.set(p.name.text, null);
        scopes.set(id.text, scope);
        return scope;
    }
    function visit(node, scope) {
        if (node.flags & ast.NodeFlags.Ambient) return;
        if (scope && node.name && ast.isIdentifier(node.name)) {
            const name = node.name.text;
            // Count ambiguous bindings before filtering by type. Even an
            // untyped, destructured or catch binding can shadow a local.
            if (ast.isVariableDeclaration(node)) {
                const unique = ast.isVariableDeclarationList(node.parent) &&
                    !scope.variables.has(name);
                scope.variables.set(name, unique ? node.name : null);
            } else if (ast.isBindingElement(node) || ast.isClassDeclaration(node)
                       || ast.isFunctionDeclaration(node)) {
                scope.variables.set(name, null);
            }
        }
        if (node.body && ast.isFunctionLikeDeclaration(node))
            scope = functionScope(node);
        else if (ast.isModuleBlock(node) || ast.isClassStaticBlockDeclaration(node))
            scope = null;
        node.forEachChild(child => visit(child, scope));
    }
    visit(source, root);
    const hints = [], locals = [];
    for (const [owner, scope] of scopes) {
        if (!scope) continue;
        const args = [];
        for (const p of scope.params) {
            if (ast.isIdentifier(p.name) && p.name.text === "this") continue;
            args.push(p.questionToken || p.initializer || p.dotDotDotToken
                ? "unknown" : await category(await checker.getTypeAtLocation(p)));
        }
        if (args.some(t => t !== "unknown")) hints.push({name: owner, args});
        for (const [name, id] of scope.variables) {
            if (!id) continue;
            const type = await category(await checker.getTypeAtLocation(id));
            if (type !== "unknown") locals.push({owner, name, type});
        }
    }
    return {hints, locals};
}

function options(ts) {
    return {
        strict: true,
        skipLibCheck: true,
        types: [],
        target: ts.ScriptTarget.ES2022,
        module: ts.ModuleKind.ESNext,
        moduleResolution: ts.ModuleResolutionKind.Bundler,
        rewriteRelativeImportExtensions: true,
        jsx: ts.JsxEmit.ReactJSX,
        newLine: ts.NewLineKind.LineFeed,
    };
}

async function compileLegacy(ts, file) {
    const program = ts.createProgram([file], options(ts));
    function check(diagnostics) {
        const errors = diagnostics.filter(d => d.category === ts.DiagnosticCategory.Error);
        if (errors.length)
            throw new Error(ts.formatDiagnostics(errors, {
                getCurrentDirectory: process.cwd,
                getCanonicalFileName: name => name,
                getNewLine: () => "\n",
            }).trim());
    }
    check(ts.getPreEmitDiagnostics(program));
    const source = program.getSourceFile(file);
    if (!source || source.isDeclarationFile)
        throw new Error("Expected a TypeScript source file");
    const types = await collectHints(ts, source, program.getTypeChecker());
    let js;
    const result = program.emit(source, (name, text) => {
        if (/\.[cm]?js$/.test(name)) js = text;
    });
    check(result.diagnostics);
    if (result.emitSkipped || js === undefined)
        throw new Error("TypeScript did not emit JavaScript");
    return {js, ...types};
}

// TypeScript 7.1 exposes the native compiler over stdio. All output stays
// in memory, including when a neighbouring .js file already exists.
async function compileNative(api, ts, ast, file) {
    const program = await api.createProgram([file], options(ts));
    function check(diagnostics) {
        const errors = diagnostics.filter(d => d.category === ts.DiagnosticCategory.Error);
        if (errors.length) throw new Error(ts.formatDiagnostics(errors, api).trim());
    }
    check(await program.getProgramDiagnostics());
    check(await program.getGlobalDiagnostics());
    check(await program.getSyntacticDiagnostics());
    check(await program.getSemanticDiagnostics());
    const source = await program.getSourceFile(file);
    if (!source || source.isDeclarationFile)
        throw new Error("Expected a TypeScript source file");
    const result = await program.getJavaScriptEmit([file]);
    check(result.diagnostics);
    const output = [...result.outputFiles].find(([name]) => /\.[cm]?js$/.test(name));
    if (result.emitSkipped || !output)
        throw new Error("TypeScript did not emit JavaScript");
    const types = await collectHints(ts, source, program.getProject().checker, ast);
    return {js: output[1].text, ...types};
}

// 7.0 only exposes a read-only project snapshot. Give the native tsc and
// that snapshot the same private project, never the caller's tsconfig.
async function compile70(api, ts, ast, file, tsc) {
    const {spawnSync} = require("node:child_process");
    const dir = fs.mkdtempSync(path.join(require("node:os").tmpdir(), "whale-ts-"));
    try {
        const config = path.join(dir, "tsconfig.json");
        const rootDir = path.parse(file).root;
        const outDir = path.join(dir, "out");
        const compilerOptions = {
            strict: true, skipLibCheck: true, types: [], target: "es2022",
            module: "esnext", moduleResolution: "bundler", jsx: "react-jsx",
            rewriteRelativeImportExtensions: true, newLine: "lf", noEmitOnError: true,
            rootDir, outDir,
        };
        fs.writeFileSync(config, JSON.stringify({compilerOptions, files: [file]}));
        const result = spawnSync(process.execPath, [tsc, "-p", config, "--pretty", "false"],
                                 {encoding: "utf8", windowsHide: true});
        if (result.error) throw result.error;
        if (result.status !== 0)
            throw new Error((result.stdout + result.stderr).trim() || "Native tsc failed");
        const snap = await api.updateSnapshot({openProjects: [config]});
        const project = snap.getProject(config);
        const source = await project.program.getSourceFile(file);
        if (!source || source.isDeclarationFile)
            throw new Error("Expected a TypeScript source file");
        const types = await collectHints(ts, source, project.checker, ast);
        const name = path.relative(rootDir, file).replace(/\.([cm]?)tsx?$/i, ".$1js");
        return {js: fs.readFileSync(path.join(outDir, name), "utf8"), ...types};
    } finally {
        fs.rmSync(dir, {recursive: true, force: true});
    }
}

async function compile(file) {
    // whalec also ships a copy beside its executable, outside tools/.
    const search = [__dirname, path.resolve(__dirname, "../temp"),
                    process.cwd(), path.resolve("temp")];
    const root = process.env.WHALE_TYPESCRIPT
        ? path.resolve(process.env.WHALE_TYPESCRIPT)
        : path.dirname(require.resolve("typescript/package.json", {paths: search}));
    if (!fs.statSync(root).isDirectory()) {
        // Preserve support for selecting a legacy typescript.js directly.
        const ts = require(root);
        return {compiler: ts.version, ...await compileLegacy(ts, file)};
    }
    const manifest = path.join(root, "package.json");
    const pkg = require(manifest);
    if (!pkg.version.startsWith("7."))
        return {compiler: pkg.version, ...await compileLegacy(require(root), file)};

    // Resolve through the selected package's public export map. Loading a
    // different install from the bridge's own node_modules would mix versions.
    const fromPackage = createRequire(manifest);
    const stable = !!pkg.exports["./async"];
    const prefix = stable ? "typescript/" : "typescript/unstable/";
    const load = name => import(pathToFileURL(fromPackage.resolve(prefix + name)));
    const ts = await load("async");
    const ast = await load("ast");
    const api = new ts.API();
    try {
        const result = stable ? await compileNative(api, ts, ast, file)
            : await compile70(api, ts, ast, file, path.join(root, pkg.bin.tsc));
        return {compiler: pkg.version, ...result};
    } finally {
        await api.close();
    }
}

async function main() {
    if (process.argv.length !== 3)
        throw new Error("usage: node whale_ts.cjs <source.ts>");
    const result = await compile(path.resolve(process.argv[2]));
    process.stdout.write(JSON.stringify({version: 1, ...result}));
}

main().catch(err => {
    console.error(err.message);
    process.exitCode = 1;
});

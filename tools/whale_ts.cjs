// Optional build-time bridge. No user code is executed, even to collect types.
"use strict";
const path = require("node:path");

function loadCompiler() {
    if (process.env.WHALE_TYPESCRIPT)
        return require(path.resolve(process.env.WHALE_TYPESCRIPT));
    const search = [__dirname, path.resolve(__dirname, "../temp"), process.cwd()];
    return require(require.resolve("typescript", { paths: search }));
}

// Only bounded, homogeneous runtime categories are useful for JIT warmup.
// The checker performs the actual alias, mapped and conditional type reduction.
function collectHints(ts, source, checker) {
    const F = ts.TypeFlags;
    const names = new Map();
    function category(type, depth = 0) {
        if (!type || depth > 12) return "unknown";
        if (type.flags & F.NumberLike) return "number";
        if (type.flags & F.StringLike) return "string";
        if (type.flags & F.BooleanLike) return "boolean";
        if (type.flags & F.BigIntLike) return "bigint";
        if (type.flags & (F.Object | F.NonPrimitive)) return "object";
        if (type.isUnion()) {
            const [head, ...rest] = type.types;
            const first = category(head, depth + 1);
            return rest.every(t => category(t, depth + 1) === first)
                ? first : "unknown";
        }
        if (type.flags & F.TypeParameter)
            return category(checker.getBaseConstraintOfType(type), depth + 1);
        return "unknown";
    }
    function visit(node) {
        if (node.body && (ts.isFunctionDeclaration(node) || ts.isMethodDeclaration(node)
                       || ts.isFunctionExpression(node) || ts.isArrowFunction(node))) {
            let id = node.name;
            if (!id && (ts.isVariableDeclaration(node.parent)
                     || ts.isPropertyAssignment(node.parent)))
                id = node.parent.name;
            if (id && ts.isIdentifier(id)) {
                const args = node.parameters
                    .filter(p => !(ts.isIdentifier(p.name) && p.name.text === "this"))
                    .map(p => p.questionToken || p.initializer || p.dotDotDotToken
                        ? "unknown" : category(checker.getTypeAtLocation(p)));
                // The engine matches bytecode by name. A duplicate is ambiguous
                // even if one implementation has no useful type annotations.
                names.set(id.text, names.has(id.text) ? null : args);
            }
        }
        ts.forEachChild(node, visit);
    }
    visit(source);
    const hints = [];
    for (const [name, args] of names)
        if (args && args.some(t => t !== "unknown")) hints.push({name, args});
    return hints;
}

function compile(ts, file) {
    const options = {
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
    const program = ts.createProgram([file], options);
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
    const hints = collectHints(ts, source, program.getTypeChecker());
    let js;
    const result = program.emit(source, (name, text) => {
        if (/\.[cm]?js$/.test(name)) js = text;
    });
    check(result.diagnostics);
    if (result.emitSkipped || js === undefined)
        throw new Error("TypeScript did not emit JavaScript");
    return {version: 1, js, hints};
}

try {
    if (process.argv.length !== 3)
        throw new Error("usage: node whale_ts.cjs <source.ts>");
    process.stdout.write(JSON.stringify(compile(loadCompiler(), path.resolve(process.argv[2]))));
} catch (err) {
    console.error(err.message);
    process.exitCode = 1;
}

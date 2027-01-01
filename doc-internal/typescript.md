# TypeScript 扩展

## 内建 C11 模式

`JS_WhaleTSCompileSimple(ctx, source, len, &result)` 和 `JS_WhaleTSCompileSimpleFile(ctx, path, &result)` 在 `whalejs-ts` 内完成词法分析、类型判断和 JS 生成。可在未安装 Node 和 TypeScript 的主机上使用。命令行用 `whalec input.ts --ts simple -o output`。两个入口和完整前端使用相同的 `JSWhaleTSResult`、类型预热与释放接口。

```ts
type Amount = number;
function twice(x: Amount): Amount { return x * 2 }
const invoice = twice(21);
console.log(invoice);
```

内建模式面向小型全局脚本。支持 number、string、boolean、bigint 和这些类型的简单别名，允许带初值的 const、let、var，允许定义有参数标注的顶层具名函数。函数体可声明局部变量，末尾返回一个表达式。检查器根据字面量、已声明变量、括号、一元运算、算术、比较、条件表达式和已声明函数的调用推断变量及返回值类型。检查参数数量和类型、声明初值、后续赋值与返回值的兼容性。对常量赋值会报告类型错误。递归调用要求显式返回类型。允许 `console.log(...)` 作为输出语句。

解析器只在确认声明语境后擦去相应类型标注，保留换行和字符串内容。最后调用 QuickJS 的 compile-only 入口检查生成的严格模式语法，不执行源程序。使用 ASCII 标识符，字符串及注释支持 UTF-8。最多同时保留 256 个绑定，每个函数最多 32 个参数，表达式最多嵌套 64 层。遇到未覆盖的语法或超出限制时返回异常。需要模块、重载、枚举、泛型或控制流分析时使用完整前端。两个模式之间没有隐式进程调用。

文件入口接受 UTF-8 路径，读到文件末尾才开始编译。读取失败会抛出异常，空文件是合法的空脚本。

在项目目录执行 `whale_ts_test --simple` 可单独验证内建编译、类型诊断和 JIT 预热，不需要 PATH 上有 Node。

## 数据流与边界

编译工具 `tools/whale_ts.cjs` 使用官方 TypeScript 编译器做语法和语义检查，调用类型检查器取签名，输出 ES2022。支持 JavaScript 版 5.9.3 及 Go 版 7.0.2 和 7.1.2，入口差异及验证命令见 [外部编译器说明](typescript7.md)。枚举、命名空间、构造器参数属性、装饰器等运行时代码由 TypeScript 自己生成。默认启用 strict，保留 ESM 语义。一次返回一个入口的 JS，类型导入参与解析，值导入仍需由宿主模块加载器解析。这一步不运行用户程序。

独立 C11 静态库 `whalejs-ts` 只依赖引擎公开 API。宿主可以在开发机上运行

```sh
npm install --prefix temp --no-save --ignore-scripts typescript@5.9.3
node tools/whale_ts.cjs tests/ts/sample.ts > temp/sample.json
```

部署时将 UTF-8 JSON 交给 `JS_WhaleTSRead` 即可，运行时无 Node、npm、TypeScript 或 AOT 依赖。另一种用法是 `JS_WhaleTSCompileFile` 同步启动 PATH 上的 Node，直接读回同一格式。可指定受信任的桥脚本路径，默认从工作目录取 `tools/whale_ts.cjs`。脚本优先使用 `WHALE_TYPESCRIPT` 指定的编译器路径，也支持常规 Node 模块查找及仓库的临时安装。向进程传递独立参数，不通过命令解释器解析源路径。

## 接口

`src/whale_ts.h` 中读取和编译入口成功返回 0。失败返回 -1，并在 ctx 上保留异常。以一个未占用的 JSWhaleTSResult 接收结果，调用者用同一个 ctx 释放。编译和应用提示后即可释放。JSON 是版本化的可移植编译产物，和 JS 源码一样，只执行可信来源的产物。

```json
{"version":1,"js":"function square(x) { return x*x; }","hints":[{"name":"square","args":["number"]}]}
```

在调用 `JS_Eval(ctx, ts.js, ts.len, file, JS_EVAL_FLAG_COMPILE_ONLY | flags)` 后，对返回的字节码应用 `JS_WhaleApplyTypeHints(ctx, compiled, ts.hints, ts.count)`。flags 对脚本和模块分别取 JS_EVAL_TYPE_GLOBAL 和 JS_EVAL_TYPE_MODULE。检查异常后用 `JS_EvalFunction` 执行。全局脚本也可交给 AOT。提示只供预热，不放宽运行时检查。

## 提示的保守降级

* 类型名为 number、string、boolean、bigint、object、unknown。按运行时参数顺序排列，跳过 TypeScript 专用的 this 参数。可选、默认值、rest、未约束的泛型和混合联合类型降为 unknown。
* 利用检查器解析别名、约束、条件、映射、索引访问和字面量联合。只有全部分支对应同一类别才合并。没有已知参数的签名不输出。
* 仅收集具名实现或有明确绑定名的函数表达式和箭头函数。重载声明无函数体，忽略。遇到同名实现时舍弃该名称的提示，避免以名称跨作用域猜测目标。
* C 读取端检查版本、结构、类型名和内嵌 NUL。读取失败时清理部分结果，输出归零。

## 验证

在仓库根目录运行 `xmake run whale_ts_test`。用例覆盖离线读取、运行时代码、复杂类型降级、编译诊断和跨文件类型导入。C 侧分别调用两个相同的带提示函数，检查类型匹配时提前编译，类型不匹配时取消提前编译。编译后来自 JS 的异型调用也必须保持正确结果。

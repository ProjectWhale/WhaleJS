# TypeScript 扩展

## 数据流与边界

编译工具 `tools/whale_ts.cjs` 用官方 TypeScript Compiler API 创建 Program，做语法和语义检查，调用 TypeChecker 取签名，再用同一个 Program 输出 ES2022。枚举、命名空间、构造器参数属性、装饰器等运行时代码由 TypeScript 自己生成。默认启用 strict，保留 ESM 语义。一次返回一个入口的 JS，类型导入参与解析，值导入仍需由宿主模块加载器解析。这一步不运行用户程序。

独立 C11 静态库 `whalejs-ts` 只依赖引擎公开 API。宿主可以在开发机上运行

```sh
npm install --prefix temp --no-save --ignore-scripts typescript@5.9.3
node tools/whale_ts.cjs tests/ts/sample.ts > temp/sample.json
```

部署时将 UTF-8 JSON 交给 `JS_WhaleTSRead` 即可，运行时无 Node、npm、TypeScript 或 AOT 依赖。另一种用法是 `JS_WhaleTSCompileFile` 同步启动 PATH 上的 Node，直接读回同一格式。可指定受信任的桥脚本路径，默认从工作目录取 `tools/whale_ts.cjs`。脚本优先使用 `WHALE_TYPESCRIPT` 指定的编译器路径，也支持常规 Node 模块查找及仓库的临时安装。向进程传递独立参数，不通过命令解释器解析源路径。

## 接口

`src/whale_ts.h` 中两个入口成功返回 0。失败返回 -1，并在 ctx 上保留异常。以一个未占用的 JSWhaleTSResult 接收结果，调用者用同一个 ctx 释放；编译和应用提示后即可释放。JSON 是版本化的可移植编译产物，和 JS 源码一样，只执行可信来源的产物。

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

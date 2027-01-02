# TypeScript 扩展

## 内建 C11 模式

`JS_WhaleTSCompileSimple(ctx, source, len, &result)` 和 `JS_WhaleTSCompileSimpleFile(ctx, path, &result)` 通过 QuickJS 语法分析器和 `whalejs-ts` 的声明回调完成类型判断与 JS 生成。可在未安装 Node 和 TypeScript 的主机上使用。两个入口和完整前端使用相同的 `JSWhaleTSResult`、类型预热与释放接口。

默认执行 `whalec input.ts`，自动模式优先使用内建前端。遇到语法错误时尝试外部 TypeScript 编译器，已知类型冲突和文件读取错误直接报告。指定 `--ts simple` 只使用内建前端，指定 `--ts external` 或 `--bridge` 使用外部前端。

```ts
type Amount = number;
function twice(x: Amount): Amount { return x * 2 }
const invoice = twice(21);
console.log(invoice);
```

含类型标注的脚本使用严格模式，纯 JS 脚本保留原有模式。QuickJS 负责 JS 的语法、作用域和执行顺序，包括条件、循环、提前返回、递归、嵌套函数、闭包和异常处理。在声明位置，QuickJS 调用内建检查器解析类型，普通 JS 编译入口不启用回调。未标注的参数按 `any` 处理，`JSWhaleTSResult.implicit_any_count` 记录数量供宿主警告。显式 `any` 不计入警告。两者都不产生特定类型的运行时假设。

```ts
function fib(n: number) {
    if (n < 2) return 1;
    return fib(n - 1) + fib(n - 2)
}
console.log(fib(40))
```

上例输出 `165580141`。函数可以省略返回类型，包括自身递归调用。检查器根据字面量、已声明变量、算术、比较、条件表达式和已声明函数的调用推断类型。支持 number、string、boolean、bigint、any 和这些类型的简单别名。对已知类型检查参数、声明初值、赋值与返回值的兼容性。检查器不做跨分支的可达性或类型收窄分析，无法确定的 JS 表达式由运行时处理，省略相应的静态优化提示。

### 对象、接口和类

```ts
interface Charge { amount: number; total(rate: number): number }
class Line implements Charge {
    amount: number;
    constructor(amount: number) { this.amount = amount }
    total(rate: number) { return this.amount * rate }
}
function invoice(line: Charge) { return line.total(2) }
const order = { line: new Line(20) };
order.line.amount = 21;
console.log(invoice(order.line));
```

上例输出 `42`。对象字面量支持具名字段、变量简写及嵌套对象。可通过 `interface` 或对象类型标注声明字段和方法签名。检查器以字段名、字段类型和方法签名检查结构兼容性，检查赋值、传参、返回值和 `implements`。对象在引擎提示中统一归为 `JS_WHALE_OBJECT`。运行时仍使用普通 JS 的属性查找和类型保护。

类支持公开实例字段、普通构造器、具名实例方法、`this`、`new` 和点号读写。类型、成员及具名函数应在使用前声明。字段可带初值，带类型且缺少初值的字段需由构造器直接赋值。检查器擦除接口、`implements` 和类型标注，保留 JS 类、继承、字段与初始化顺序。继承关系的类型检查、可选成员、索引签名、构造器参数属性、访问修饰符和泛型等需使用完整前端。

解析器只在声明语境中擦去类型标注，保留换行、对象属性、标签、正则和模板字符串。编译阶段不执行源程序。普通 ES 模块的值导入和导出会保留，源码入口不加载依赖。模块调用者应安装模块加载器并用 `JS_WhaleTSCompileBytecode` 的 `JS_EVAL_TYPE_MODULE` 模式编译。类型名使用 ASCII 标识符。最多同时保留 256 个绑定，每个函数最多 32 个参数，检查器嵌套上限为 64 层。每次解析最多分配 256 个对象类型、1024 个成员和 256 个函数签名。遇到未覆盖的类型语法或超出限制时返回异常。类型导入、重载、枚举、泛型和完整控制流类型分析需使用外部前端。内建 API 不启动外部进程。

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

在 `src/whale_ts.h` 中，输出 JSWhaleTSResult 的函数成功返回 0，失败返回 -1 并保留异常。调用者用同一个 ctx 释放结果。JSON 是版本化的可移植编译产物，和 JS 源码一样，只执行可信来源的产物。可选字段 locals 记录顶层和函数内的变量类型。

```json
{"version":1,"js":"function square(x) { const y=x*x; return y; }","hints":[{"name":"square","args":["number"]}],"locals":[{"owner":"square","name":"y","type":"number"}]}
```

用 `JS_WhaleTSParseSimple(ctx, source, len, file)` 直接解析小型脚本，或把前端结果交给 `JS_WhaleTSCompileBytecode(ctx, &ts, file, eval_type)`。两者返回带参数和局部类型信息的编译结果，失败时返回 JS_EXCEPTION。检查异常后可以调用 `JS_EvalFunction` 或交给 AOT。见[字节码类型接口](typed-bytecode.md)。

## 提示的保守降级

* 类型名为 number、string、boolean、bigint、object、unknown。按运行时参数顺序排列，跳过 TypeScript 专用的 this 参数。可选、默认值、rest、未约束的泛型和混合联合类型降为 unknown。
* 利用检查器解析别名、约束、条件、映射、索引访问和字面量联合。只有全部分支对应同一类别才合并。没有已知参数的签名不输出。
* 仅收集具名实现或有明确绑定名的函数表达式和箭头函数。重载声明无函数体，忽略。遇到同名实现时舍弃该名称的提示，避免以名称跨作用域猜测目标。
* C 读取端检查版本、结构、类型名和内嵌 NUL。读取失败时清理部分结果，输出归零。

## 验证

在仓库根目录运行 `xmake run whale_ts_test`。用例覆盖离线读取、运行时代码、复杂类型降级、编译诊断和跨文件类型导入。C 侧分别调用两个相同的带提示函数，检查类型匹配时提前编译，类型不匹配时取消提前编译。编译后来自 JS 的异型调用也必须保持正确结果。

# 外部 TypeScript 编译器

`tools/whale_ts.cjs` 为独立 C11 扩展 `whalejs-ts` 提供完整的 TypeScript
编译服务。内建检查器的语法范围见 [typescript.md](typescript.md)。
外部模式使用选定的微软官方 npm 包，启用 strict，输出 ES2022。
不加载用户配置或执行待编译脚本。

| 实测版本 | 检查与类型查询 | JS 输出 |
| --- | --- | --- |
| 5.9.3 | JavaScript Compiler API | Program.emit |
| 7.0.2 | Go 编译器的 `typescript/unstable/async` 项目快照 | 同一包的原生 tsc |
| 7.1.2 | Go 编译器的 `typescript/async` 与 `typescript/ast` | Program.getJavaScriptEmit |

[微软的 7.0 发布说明](https://devblogs.microsoft.com/typescript/announcing-typescript-7-0/)
介绍了 Go 实现与接口限制。[7.1 发布说明](https://devblogs.microsoft.com/typescript/announcing-typescript-7-1/)
列出了新版 API 入口。7.x 的包根只提供版本，不能继续直接调用旧版
`createProgram`。桥根据所选包的导出表选择接口。缺少本机编译器或检查
失败时直接报告错误，不会改用另一份安装。

7.1 通过标准输入输出和原生编译器通信，先检查项目、全局、语法和语义
诊断，再请求入口 JS。7.0 的快照没有发码接口，桥用私有临时配置调用
同包的 tsc，并使用同一配置读取快照，最后移除临时目录。
两个版本的类型查询都来自该版本的原生检查器。可选参数、混合联合类型、
未约束泛型和重名实现沿用旧版的保守规则。返回 JSON 的协议版本仍为 1，
`compiler` 字段记录编译器版本，便于核对工具来源。

## 局部变量

协议版本 1 的可选 `locals` 数组记录入口源码中可唯一定位的变量，和参数
签名 `hints` 分开。下面的两条记录分别属于模块顶层和 `subtotal` 函数。

```json
{"locals":[{"owner":null,"name":"invoice","type":"number"},{"owner":"subtotal","name":"line","type":"object"}]}
```

对普通变量声明的标识符查询检查器，包括显式标注和推断类型。类别沿用参数
规则，跳过 `unknown`。名单覆盖顶层、具名函数、方法以及有直接绑定名的
箭头函数和函数表达式。没有参数提示的函数也可以有局部变量。每个入口单独
收集，依赖模块的变量由对应模块的编译结果提供。

同名函数或方法、同一函数内遮蔽的同名变量无法按名字唯一匹配，省略对应
提示。解构、环境声明、匿名回调、构造器、访问器以及命名空间或类静态块
自己的变量也不向外层传播。类型只描述声明，运行时仍须保留动态检查。
编译和查询字节码上的信息见 [编译接口](typed-bytecode.md)。

## 复现

在仓库根目录用 Node.js 24 和 npm 分别安装，保留平台对应的可选依赖。
每次设定 `WHALE_TYPESCRIPT` 为对应安装的 typescript 包目录。
在仓库根目录使用 `npm install --prefix temp` 安装时也可以省略该环境变量。
源码和 `whalec` 输出目录中的桥都能从当前工作目录查找 `temp/node_modules`。

```sh
for v in 5.9.3 7.0.2 7.1.2; do
    npm install --prefix "temp/ts-$v" --no-audit --no-fund --ignore-scripts "typescript@$v"
    export WHALE_TYPESCRIPT="$PWD/temp/ts-$v/node_modules/typescript"
    python3 tests/ts/verify_bridge.py "$v"
    xmake run whale_ts_test
done
```

桥测试核对编译器版本、签名、变量类别与作用域、跨文件类型解析、运行时代码、错误诊断和
路径处理。向 `verify_bridge.py` 追加构建输出目录后，它还会检查 `whalec` 旁的桥
与源码一致、测试该副本并启动 C 测试。C 测试验证引擎收到类型提示后的预热和类型不匹配保护。
Linux x64 还用 7.1.2 运行 `python3 tests/aot/verify.py build/linux/x86_64/release`。

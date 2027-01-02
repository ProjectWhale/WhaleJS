# AOT 编译器与 Linux libc

`whalec` 对每个程序只生成一种 C11 源文件。SDK 中的
`JSWhaleAOTEntry`、`JSWhaleAOTUnit` 和 `JS_WhaleAOTRunProgram`
与 C 输出使用同一份声明。生成器在自身的构建阶段把这几条声明展开为文本。
生成的文件默认提供 `main`。由宿主提供入口时定义 `WHALE_AOT_NO_MAIN`。
它没有 `#include`，无需宿主的系统头文件、QuickJS 头文件或 Node。
数值函数中的私有 JSValue 临时量不会通过离线调用接口传给引擎。
两个回调仅传递数字、指针和状态，保守入口借用引擎的不透明帧。

| 调用 | 产物 | 依赖 |
| --- | --- | --- |
| `whalec main.js -o app` | `app.c`、`app.h` 和宿主可执行文件 | Windows、Linux 的 x64、ARM64 使用随包的 `whale-link`，其他平台调用系统 GCC |
| 加 `--emit-c` | 仅 C 和头文件 | 无需目标头文件或 C 编译器 |
| 加 `--cc gcc` | C、头文件和可执行文件 | 指定外部编译器，使用目标 CRT 和目标静态库 |
| 加 `--target x86_64` | 另有 ELF 可重定位对象 | 宿主匹配时仍生成可执行文件，跨架构或加 `--emit-obj` 时保留对象供目标工具链链接 |

在 Linux x86-64 上，先选择目标 libc，再用对应的工具链构建
`libwhalejs-aot.a`，该归档已包含引擎。目标库、启动文件、动态加载器、
系统库和最终链接器必须匹配。已有的 glibc 开发包不能当作 musl 开发包。
`--libdir` 指定目标库目录。未指定时 `whalec` 在自身目录和开发包的
`../lib` 下寻找库，无法据此判断目标 libc。离线运行时可以关闭 JIT。
使用同一版本的引擎和序列化格式，始终只加载可信产物。

例如已有两套目标库时，可以使用同一个编译器前端。

```sh
"$bin/whalec" main.js -o glibc-app --cc gcc --libdir "$glibc_lib"
"$bin/whalec" main.js -o musl-app --cc musl-gcc --libdir "$musl_lib"
```

也可以将同一个 x86-64 TinyCC 对象交给目标工具链。
`host.c` 包含 `app.h` 并在 main 内返回 `whale_program(argc, argv)`。

```sh
"$bin/whalec" main.js -o app --target x86_64 --emit-obj
musl-gcc -std=c11 -no-pie host.c app.o "$musl_lib/libwhalejs-aot.a" \
    -lm -lpthread -ldl -o app
```

## 验证

在安装了 GCC、binutils 和 musl-tools 的 Linux x86-64 主机上，先执行
常规 glibc 构建，再从仓库根目录运行下列命令。

```sh
python3 tests/aot/verify_libc.py build/linux/x86_64/release
```

脚本在临时目录中用 musl-gcc 重新编译无 JIT 的目标库。
同一份多文件程序分别通过 GCC 和 TinyCC 生成目标代码，比较各模式输出的
C 和头文件，验证不使用系统头文件的编译。再检查每个动态可执行文件
声明的 ELF 加载器，分别在 glibc 和 musl 上核对数值快路径、对象转换次数、
模块绑定与异步恢复结果。附加静态 musl 链接检查，无需部署动态加载器。
其他架构、不同字节序或不同版本的引擎需要单独验证。

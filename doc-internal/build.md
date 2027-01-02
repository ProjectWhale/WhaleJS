# 构建与分发

使用 C11、xmake 3.x 和 Python 3。Windows 选 MinGW-w64，ARM64 用
LLVM-MinGW 的 aarch64-w64-mingw32 工具链。macOS 的 xmake 平台名为
`macosx`。例如在 Linux x86-64 上执行

```sh
xmake f -y -p linux -a x86_64 -m release
xmake -y
xmake run whale_test
xmake whale_pack
```

## 扩展的构建入口

根目录的 `xmake.lua` 加载 `extensions.lua`。两个静态库均为默认目标，
单独构建时不依赖另一扩展。`whalejs-aot` 直接复用引擎的源文件和编译选项，
把运行时对象放入同一归档。`whale_ts_test` 链接 TS 扩展和引擎，
`whale_aot_test` 只链接 AOT 归档。`whalec` 同时链接两个扩展，并构建
同目录下的三个 TinyCC 交叉工具。Windows 和 Linux 的 x64、ARM64 开发包还
包含 [whale-link](aot-link.md)，用于在没有外部编译工具的环境下生成宿主程序。

```sh
xmake build -y whalejs-ts whalejs-aot
xmake build -y whalec whale_ts_test whale_aot_test
xmake run whale_ts_test --simple
xmake run whale_aot_test
```

CI 在全量构建前显式构建上述目标。前两项输出 `libwhalejs-ts.a`
与 `libwhalejs-aot.a`。构建库和使用 C11 内建模式都不依赖 Node。
[外部 TypeScript 编译器验证](typescript7.md) 另测官方 JS 版和 Go 版。

## 目标和 ABI

* Windows x64、Linux x86-64 的 JIT 可用两个后端。Windows 专用的机器码探针
  只在 Windows x64 编译。其他架构不能引用 x86-64 直接发码后端。
* Windows ARM64、Linux aarch64、macOS arm64 用 TinyCC 的 ARM64 后端。
  macOS 的 TinyCC 在私有映射中重定位，完整写入后只把代码页切为 RX。
  数据从下一页起保持可写。原生后端测试同时验证执行代码和修改静态数据。
  Windows ARM64 的 Wasm 原生翻译会触发访问冲突，该平台暂用 wasm3 执行
  Wasm，JS JIT 和独立编译器不受影响。
  JIT 生成的 JSValue 采用 16 字节结构。Windows x86 的 QuickJS 则采用
  8 字节 NaN boxing，因此 x86 和没有对应后端的平台默认使用解释器。
* 任意平台可配置 `--jit=n`。此时 `JS_WhaleGetJitMode` 恒为
  `JS_JIT_OFF`，Wasm 使用 wasm3。AOT 的独立交叉工具与宿主 JIT 分开构建。
  `whale_test` 验证解释器结果、诊断接口及无编译请求，线程测试也检查编译计数。

## 分包与验收

`xmake whale_pack` 构建目标后写入 `build/package/`，按平台和架构分成
`*-devel.zip` 和 `*-preview.zip`。开发包包括头文件、静态库、动态库、
Windows 导入库及 `bin/` 下的编译工具和 TS 桥。外部 TS 模式另需 Node.js 和
typescript 包。预览包只带命令行解释器、嵌入示例、Wasm 示例与许可证。
打包时只接受当前目标目录的文件，缺失时立即失败。

CI 对所有发布目标检查两个压缩包的 CRC、文件清单、可执行位、CPU 架构，
从包中取出示例单独运行，分别用开发包的静态库、动态库重新编译嵌入示例。
再从临时目录调用开发包的 `bin/whalec` 读取 TS，使用 `--cc` 指定本机
C 编译器，自动查找同一开发包内的 `lib/`，执行生成的程序并核对输出。
支持内建链接的目标还要清空 PATH、禁用外部 TS、重新编译修改后的输入，
删除源文件后再验证独立程序的新输出。

Linux RISC-V 任务使用 `gcc-riscv64-linux-gnu` 和 `qemu-user`。无 JIT 目标
也分成 `*-cross-riscv64-devel.zip` 和 `*-cross-riscv64-preview.zip`。
测试确认 ELF 机器类型为 RISC-V，在 `qemu-riscv64 -L /usr/riscv64-linux-gnu`
下运行所有预览程序、静态与动态链接的嵌入示例。该任务没有目标架构的
Node.js，开发包中的编译工具只检查 CPU 类型，六个原生任务另测 TS 编译。

```sh
xmake f -y -p cross -a riscv64 --sdk=/usr --cross=riscv64-linux-gnu- -m release --jit=n
xmake whale_pack
python3 tools/check_packages.py cross riscv64 riscv64-linux-gnu-gcc
```

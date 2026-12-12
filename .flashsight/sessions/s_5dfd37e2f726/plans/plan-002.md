<!-- flashsight-plan status:done seq:2 turn:1794325128998 -->
# mix64 进入原生路径 —— 达成（2.3x）

## 结论

**达成。** 91 → **0** 个函数保留解释器，`mix64` 走原生路径，
同一工作量 wasm3 **1560ms** → 翻译后 **660ms**（2.3x），结果与 Node 逐位相同。

## 真正的根因（推翻了上一轮的判断）

上一轮（`<169b>`）认定 mix64 只剩"loop 结果无人使用"一条规则没做。逐字节重解 body 后
这个前提是**错的**：两个 loop 都是 `bt=0x40`（无结果类型），`close_ctrl` 的拒绝从未触发
——函数早就能整份翻译，问题在**常量**，而且是两个独立的精度洞：

1. `case 0x42` 把 `i64.const` 的立即数读进 `int32_t` → 高 32 位丢失；
2. `emit_expr` 用 `dnum((double)(uint64_t)ival)` 输出，而 token 接口的数字通道是
   `double` → **任何 > 2^53 的常量被四舍五入**。

`i64.const 0xfffffffc` 因此变成 `2^64-4` 而不是 `2^32-4`，`for (i = 0; i < (n & ~3); i += 4)`
永不收敛。n=1/3 不进展开循环所以对，n≥4 挂死。

## 做法

- `iv` 改 `int64_t`，i32 那支显式窄化；
- 输出端按 **16 位分段重建**：`((ull)a<<48)|((ull)b<<32)|((ull)c<<16)|d`。
  每段是小非负整数，既绕开 double 精度，也绕开 `(cast)负字面量` 被 TCC 拒绝；
- 顺带修正 `ops[]` 里 64 位比较整组错位一个 opcode（0x51 是 `i64.eq` 不是 `i64.ne`）；
- `i64.eqz`(0x50) 从"显式拒绝"改为真正翻译（N_NOT）。

## 验收

| 项 | 结果 |
|---|---|
| `whale_wasm_test` | ok，"kept the interpreter" 整行消失 |
| `whale_test` / `whale_promise_test` | ok（7 个 compilation failed 与基线一字不差） |
| mix64 vs Node | n=1/3/8/1000 逐位相同 |
| 性能 | 1560ms → 660ms（2.3x，best of 3，交替测得） |
| 新回归测试 | `MASK64_MODULE`；把解码改回 `(int32_t)` 立刻红 |

## 方法教训

- `WHALE_JIT_SRC=<file>` 能把生成的 C 镜像出来，但被 `#ifdef WHALE_DEBUG` 包着，
  必须 `xmake f --whale_debug=y`；这条路比反汇编快一个数量级。
- `xmake` 在 `git stash pop` 之后不会重编，验证性能前要 `touch` 源文件，
  否则测的是旧库（本轮因此拿到过一次假数据）。
- 测试文件是**混合行尾**（289 行 CRLF / 855 行 LF），用整文件写入会把 diff 变成
  900 行。只能用字节级锚点插入。
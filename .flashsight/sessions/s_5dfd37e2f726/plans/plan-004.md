<!-- flashsight-plan status:done seq:4 turn:1794334517267 -->
# wwx64 后端优化 —— 两个真 bug + 接管面扩大（阶段性完成）

## 结论

wwx64 修了两个真实缺陷，接管面从 8 个 perftest case 扩大到 **11 个**，
其中 10 个达到或反超 TinyCC（唯一例外 `nested`，原因已查明且不可比）。

## 做了什么

1. **修 `minmax` 算错数（正确性 bug）**：`ww_negsd` 用 `xorpd`（128 位全异或），
   但标量 double 只在低 64 位，而符号位掩码放在了高 lane。于是 `-1e30` 仍是
   `+1e30`，`hi - lo` 返回 `1e30` 而不是 `6000046`。改成 `{sign, 0}`。
2. **修局部索引解码（接管面 bug）**：`op <= OP_get_loc3` 在 opcode 表里
   `get_loc8`(199) 排在 `get_loc0`(203) **之前**，所以对 `_8` 变体也成立，
   减法得负数 → 直接拒绝且无诊断。`get/put/set_loc` 三处都错，都修了。
   后果：任何用第 4 个以上局部的函数都进不了 wwx64。
3. 撤回无实测支撑的 `mod` 降级和 `WHALE_VSER_MAX` 调小。

## 性能（perftest，`WHALE_NO_MEMO=1`，TinyCC → wwx64）

| case | TCC | wwx64 | |
|---|---|---|---|
| fib | 81 | **48** | 1.7x |
| arith | 103 | **62** | 1.7x |
| floatlit | 95 | **64** | 1.5x |
| mixed | 178 | **139** | 1.3x |
| branch | 53 | **41** | 1.3x |
| minmax | 86 | **36** | 2.4x |
| locals | 97 | **82** | 1.2x |
| loop_sum | 63 | **60** | ~ |
| ident | 12 | **10** | ~ |
| nested | 16 | 99 | **回退** |

## `nested` 回退的定性（已查明，不做）

读 gcc -O2 的汇编：它把整个循环体**常量折叠**了（`a..e` 全是字面量局部），
循环退化为 `addsd` + `comisd` 两条。所以 17ms 是 2000 万次空循环。
**这不是 LICM 缺口，是常量传播缺口**，而 wwx64 是单遍 walk、没有 pass 框架。
只影响一个 case，且 wwx64 仍 opt-in，默认路径不受影响。

## 验收

- 25 个 perftest 的 check 值与 TinyCC 逐条一致
- `whale_test` ok（两种后端）、`whale_wasm_test` ok
- 提交：`ad5c509`（代码）、`fe8fc47` / `404a77c`（notes）

## 还剩的（未做）

wwx64 离 gcc 对**同一份生成 C** 的 17ms 仍差 3 倍（TinyCC 是 80-104ms）。
更大的墙是接管面：另外 14 个 case 里 12 个连 TinyCC 都编译失败
（`get_field2` 4 个、`push_atom_value` 对象槽耗尽 3 个、`array_from` 等），
对象槽的 15 上限受类型字节编码约束，`whale_jit.h` 有静态断言锁着。
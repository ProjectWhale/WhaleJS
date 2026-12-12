<!-- flashsight-plan status:done seq:3 turn:1794334517267 -->
# JS 前端 / wwx64 优化 —— 达成阶段性结论：瓶颈在后端

## 结论

按"消除编译失败"方向做到了 fib 能编译，但**测量推翻了方向**：
同一份生成的 C，**gcc -O2 = 17ms**，**TinyCC = 80-104ms**，手写 C = 6ms。
差距在后端代码质量（5x），不在翻译器（3x）。

## 做了什么

1. **查明 fib 从不编译**：闭包槽把"本函数自身"标成 `WHALE_T_VRFN`（内联目标），
   内联器无法展开自递归体会拒绝 → 调用点退回引擎调用 → 结果类型不透明 →
   `return` 判非数值 → 整函数放弃。修正后 fib 能编译。
2. **自我更正**：先前报的"fib 75→5ms"是**纯函数 memo 缓存**，不是修复。
   perftest 用 `WHALE_NO_MEMO=1`，真实数字 80-104ms vs 基线 85-107ms，无差别。
3. **真正的收益来自放开 wwx64 准入**：去掉 `!var_ref_count && !closure_var_count`
   后 wwx64 才能接管 fib 等函数。perftest（`WHALE_NO_MEMO=1`）TinyCC → wwx64：

   | case | TCC | wwx64 |
   |---|---|---|
   | fib | 81 | **48** |
   | arith | 103 | **62** |
   | floatlit | 95 | **64** |
   | mixed | 178 | **139** |
   | branch | 53 | **41** |
   | loop_sum | 63 | **56** |

4. **撤回两处无实测支撑的改动**：`mod` 的非数值降级（无可测收益）、
   `WHALE_VSER_MAX` 64→8（无差别）。

## 当前 wwx64 接管率

25 个 perftest 中 **8 个**被 wwx64 接管（arith/bitops/branch/fib/floatlit/ident/
loop_sum/mixed）。其余：12 个 TCC 就编译失败（对象槽 15 上限、array_from、
get_field2 接收者非槽），5 个没走 JIT。

## 验收

- `whale_test` ok（两种后端），`whale_wasm_test` ok
- perftest check 值全不变
- 提交：`c74c518`（代码）、`97eff1b` / `37a99f8`（notes 更正与记录）

## 下一步（未做）

wwx64 离 gcc 的 17ms 还有 3 倍。先扩大接管面（对象槽编码是最大的墙：
类型字节高 4 位只装得下 15 个槽，`whale_jit.h` 里有静态断言锁着），
再谈寄存器分配质量。
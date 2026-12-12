<!-- flashsight-plan status:active seq:4 turn:1797087800022 -->
# 收尾：残留 token 流 bug + 12 例回退

## 起点
`plan-003` 已把 `wrong=0` 做到，但留了一个明确没修完的观察：

> `call_chain` 里 `run` 的生成器 bail（`gen_ok=0`）之后，下一个函数 `c` 的编译单元里混进了 `run` 的循环体（`'L1' undeclared`，`c` 只有 6 字节码却生成了 2377 个 token）。加 `JS_WhaleTokSinkTruncate(0)` 到 bail 路径没有解决，说明残流不在 sink 里。

这是**状态泄漏**：一次失败的编译污染下一次编译。虽然当前 `wrong=0`，但它意味着生成器在 bail 后没有回到干净状态，任何新的 bail 路径都可能踩到。优先级高于剩下的回退用例。

## 做法
1. 先确认基线：构建、`python temp/stress/run.py`（61 例 wrong=0）、`xmake check_exports`、perftest 25 例。
2. 复现并定位残流：用 `call_chain` 单例，在 `whale_jit.c` 里追 token 输出的所有缓冲（`whale_out_*`、`whale_out_owner`、`whale_tok` 的 sink 与游标），确认 bail 时哪一个没被重置。
3. 修掉它，验证 `c` 的编译单元 token 数回到个位数、`call_chain` 的 TCC 回退消失。
4. 剩下的回退用例逐个看首个 `[bail-step]`，能修则修，设计限制则写进 notes 并说明原因。
5. 全量回归 + 提交。

## 验收
- 压测 `wrong=0`，且不再有"下一个函数混进上一个函数的 token"。
- perftest 25/25、`whale_test`、`whale_wasm_test`、`check_exports` 全绿。
- 每个仍回退的用例在 notes 里有一句可验证的原因。

<!-- flashsight-plan status:done seq:7 turn:1794594315556 -->
# x_mix 编译失败：先分清「生成器放弃」与「TinyCC 报错」

## 上一轮留下的结论需要复核

上一轮把 `x_mix` 的失败归到 `fold_materialize` 物化时缺 `(double)`，
依据是 `core_13` 的生成 C 里有 `_wsv[1] = ((int)(...) | (int)(...));`（int 存进 double 槽）。

但本轮实测 `temp/xmix.js`：

```
[bail-step] pos=51 op=142 (inc) sp=1 line=13765
whale jit: gen gave up at pos=51 op=142 (inc) bail=13765
```

**生成器在 `OP_inc` 处就放弃了**，`whale_gen_ok = 0`，TCC 根本没看这个单元。
`WHALE_JIT_FAILSRC` / `WHALE_JIT_SRC` 都没有产出文件，正是这个原因
（前者有 `if (whale_gen_ok)` 门，后者要走 TCC 的 parser）。

所以「`x_mix` 因为 `int ^ double` 编不过」这个说法，至少对 `temp/xmix.js`
这个探针是**不成立的**——它压根没走到 TCC。

## 目标

1. 用能让 `x_mix` 本身成为编译单元的探针，确认它的真实失败点（生成器放弃 / TCC 报错）。
2. 若是 `OP_inc` 那类生成器放弃，定位 `cur[]` 的类型来源并修。
3. 若是 TCC 报错且确实是 int/double 物化问题，再改 `fold_materialize`。

## 约束

- 不预设结论：每一步都要有 dump 或生成源码作证据。
- 期望值先用 node 对一遍，不手算。
- 收尾跑 `whale_test` / `whale_wasm_test` / perftest 25 例 check 对照。

## 验收

- `x_mix` 形状要么被编译且数值正确，要么失败点有明确记录。
- 所有测试与 perftest check 不回退。

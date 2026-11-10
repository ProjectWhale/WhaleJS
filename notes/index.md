
<181>(下一条线索，已精确定位未做): **`bitops` 那个 `(c ? 1 : 0) == 0` 来自 compare+branch 融合失败后的兜底**。追了两层才看清：

- `(c ? 1 : 0)` 不是 pending 表达式，是 `whale_jit.c:9155`（`dst >= 0` 的槽写入）**已提交的完整语句**；`if` 再从那个槽读。所以我最初想的"在消费端剥掉 `? 1 : 0`"是错的——那条路我试过，因为 `wt('(')` 在 fold sink 打开时被缓冲、而 `JS_WhaleTokPush` 又绕过 sink 记账，混用导致 token 顺序错乱，生成出 `if ! typedef union {`。已回退。
- 真正的来源是 **9199 的兜底**：`if_false` 的 compare+branch 融合（`9167`）要求 `whale_next_is_branch(...)` **且** `whale_fuse_span_clear(targets, from, to)`，后者要求区间 `[from, to)` 内**没有任何跳转目标**（`whale_jit.c:1040`）。`bitops` 的区间里恰好有 `L51`，于是融合被拒，退回"先物化成 0/1 再比较"。

**改法**：给 `whale_fuse_span_clear` 一个"允许的目标"参数，区间内只有那个目标时也算清除。**没做的原因**：融合会改变发射形状，而 `9162` 的注释写明 "State machine mirrors the unfused push-plus-if"——两边的 `cur[]/sp/seen[]/snap[]` 必须完全一致，判错就是静默错答。做它需要先构造一个能触发该形状的最小用例（区间内含分支自身目标）并对照 check 值，这比我这一轮剩余的位置更合适开新一轮。

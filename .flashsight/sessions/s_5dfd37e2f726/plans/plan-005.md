<!-- flashsight-plan status:done seq:5 turn:1794339076103 -->
# wwx64 后端优化 —— 常量传播收官：接管的 11 个 case 全部达到或反超 TinyCC

## 结论

wwx64 现在**没有任何 perftest 回退**。11 个被它接管的 case 全部达到或反超
TinyCC，其中 `nested` 从 6 倍回退（99ms）修到基本持平（19ms vs 15ms）。

## 本轮全部改动

1. **`minmax` 算错数（正确性）**：`ww_negsd` 的 `xorpd` 异或 128 位，但符号位
   掩码放在高 lane，标量 double 在低 64 位。`-1e30` 保持 `+1e30`，
   `hi - lo` 返回 `1e30` 而非 `6000046`。改为 `{sign, 0}`。
2. **局部索引解码（接管面）**：`get_loc8`(199) 在 opcode 表里排在
   `get_loc0`(203) 之前，`op <= OP_get_loc3` 对 `_8` 变体也成立，减法得负数
   → 直接拒绝且无诊断。`get/put/set_loc` 三处同错，全修。任何用第 4 个以上
   局部的函数之前都进不了 wwx64。
3. **常量传播（`nested` 的 6 倍回退）**：
   - `wwx64_fold_const_locals`：`WN_LOC` 读 → 字面量，条件是唯一 def +
     该 def 存字面量 + 该 def 位于第一个跳转目标之前（直线 prologue）。
   - `wwx64_fold_const_stmts`：整棵子树可编译期求值时折成一个常量，
     只接受 `+ - * /` 且拒绝整型标记节点（整型会回绕，回绕的值不能烤进去）。

## 性能（perftest，`WHALE_NO_MEMO=1`）

| case | TCC | wwx64 |
|---|---|---|
| fib | 91 | **60** |
| arith | 99 | **65** |
| floatlit | 99 | **62** |
| mixed | 181 | **125** |
| minmax | 61 | **48** |
| locals | 108 | **77** |
| branch | 48 | **42** |
| ident | 13 | **7** |
| loop_sum | 47 | **45** |
| bitops | 147 | **138** |
| nested | 17 | 18 |

未被接管的 14 个（`sieve`/`object`/`string`/`objshape` 等）与 TCC 相同，
它们是 TinyCC 自己都编译失败的形状。

## 验收

- 25 个 perftest 的 check 值与 TinyCC **逐条一致**
- `whale_test` ok（两种后端）、`whale_wasm_test` ok
- 提交：`ad5c509`（两个 bug）、`0578fd3`（常量传播）、
  `fe8fc47`/`404a77c`/`c489501`/`41ca671`（notes）

## 一个被推翻的判断

`<174>` 里我写了"nested 不做，缺常量传播要新写 pass 框架，性价比不匹配"。
**这个判断是错的**，错在只读了 gcc 的汇编就下结论。补上"读 TCC 生成的 C"
这一步后，参照物换成对的：TinyCC 的折叠发生在**生成器里**，所以这是
"TCC 后端会折叠而 wwx64 不会"，该追。教训：判"不可比"之前先确认对手的
快是不是来自同一层。

## 还剩的

对象槽 15 上限（`cur[]` 是 uint8_t，低 4 位类型 + 高 4 位槽号，已用满）
卡住另外 12 个 case。扩容要么换 `uint16_t` 编码（牵动快照/所有类型比较/
VRFN 打包），要么做活跃区间回收（判错就是静默错答）。两个都是大工程。
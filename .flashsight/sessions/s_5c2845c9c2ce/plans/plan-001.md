<!-- flashsight-plan status:done seq:1 turn:1796802998093 -->
# WhaleJS：编译失败收尾 + 以 wwx64 为基地的性能提升

## 目标
1. 继续消除 perftest 的编译失败（`[bail-step]` → 整函数回退解释器）。
2. 性能提升**以 wwx64 直发后端为基地**（用户指定），不再继续打磨 TCC 路径的生成器。

## 现状基线（本轮实测，`WHALE_NO_MEMO=1`，node / TCC / wwx64）
| case | node | TCC | wwx64 | 编译失败首个 bail |
|---|---|---|---|---|
| bitops | 15 | 139 | 124 | 无（已编译） |
| locals | 26 | 93 | 73 | 无 |
| mixed | 56 | 176 | 127 | 无 |
| objshape | 69 | 139 | 145 | array_from |
| fib | 32 | 101 | 32 | push_atom_value |
| minmax | 50 | 110 | 34 | 无 |
| branch | 31 | 68 | 32 | 无 |

编译失败 13 例，首个 bail 站点只有 5 类：
`push_atom_value`(fib/object/sieve/string)、`add|sub`(arr_methods/array/immutable_update/objfields)、
`call1`(closure)、`call3`(list_reconcile/nested2d)、`call2`(props_diff)、`array_from`(objshape)。
其中 `add|sub` 与 `push_atom_value` 全部是**对象槽耗尽**（`whale_objs >= WHALE_CALL_BASE` = 15，只增不减）。

## 已验证的改动（本轮）
1. `<239>` 修复：`whale_var_ref_feeds_call` 从 48 条盲扫改为按 `JS_WhaleOpArity` 跟踪栈深度。
2. `OP_lnot` 接受已停靠值（`JS_WhaleObjToBool`），`!shallowEq(a,b)` 不再整函数回退。
   → props_diff 的 `mod` bail 消失，bail 站点推进到 `call2`。

## 下一步（按性价比排序）
1. **bitops 8x 差距**：确认 wwx64 是否接管；若是，看循环体是否每轮做 double↔int32 往返。
2. **locals / mixed 2-3x 差距**：wwx64 寄存器分配是否把循环变量溢出到内存。
3. 编译失败：对象槽 15 上限是结构性约束（类型字节高 4 位），需先量化"抬到 31 能救回几个 case"。

## 验收
- 每个 case 的 `check` 与 node/TCC 一致（perftest 自动比对，零 mismatch）。
- `whale_test` / `whale_wasm_test` 两种后端全过。
- 性能数字逐例记录进 notes。

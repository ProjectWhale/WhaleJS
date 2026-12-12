<!-- flashsight-plan status:done seq:2 turn:1796867518870 -->
# 编译失败收尾（正确性）+ 激进类型假设（int64/int32 驻留）

## 用户最新方向（优先级）
1. **编译失败是正确性问题**，不是"性能小问题"。剩 10 例 `[bail-step]` 整函数回退解释器，必须修。
2. 字符串等不方便编译的，**用函数内联代替装箱**；封装 C 函数到 JS 也可以内联。
3. bitops 的差距来自**不够激进的类型假设**：可证明为数字的值可以用 int64/int32 驻留（V8 的做法）。

## 现状（本轮实测 `WHALE_JIT_DUMP=1`，`WHALE_NO_MEMO=1`）
10 例编译失败，首个 bail 只有两类，全部在**只执行一次的顶层 `<eval>`**：
| 站点 | 用例 | 现象 |
|---|---|---|
| `push_atom_value` line=10504 | arr_methods, closure, fib, object, sieve, string | `objs=15` |
| `get_field2` line=11210 | array, list_reconcile, nested2d, props_diff | `objs=15` |

两者都是 `whale_objs >= WHALE_CALL_BASE(15)`：对象槽计数器**单调递增**，只在 `drop` 时做高水位回收。顶层脚本里 `console.log`/`Date.now`/函数字面量/字符串常量各占一个槽且永不归还，15 个槽很快用光。

`cur[]` 是 `uint8_t`，槽号塞在高 4 位（`WHALE_OBJ_T(slot) = type | ((slot+1)<<4)`），所以槽号 0..14 —— 15 是**编码上限**，不是策略上限。

## 做法
### A. 让对象槽真正可回收（通用，不是打补丁）
把"分配即永久占用"换成**按 liveness 回收**：
- 槽号的寿命 = `cur[]` 里还有没有引用它（栈槽 + 局部变量槽）。
- 在每个基本块边界（`targets[pos]`）和 `drop` 处，把没有引用的槽放回自由表。
- 自由表必须**跨跳转一致**：给 `cur[]` 的同一份 snapshot 机制加上"槽占用位图"，在 jump target 处合并（取并集，保守），保证不会把一条边上还活着的槽分给另一条边。

### B. bitops：让可证明的 int32 驻留在 GPR 池
`loc_is_int` 机制已在（`if (0)` 关掉）。上次失败的原因是**只允许留在帧槽**（`groups[i].reg = -1`），而池寄存器是 xmm（double）。正确做法：
- 给 int 驻留的 local 分配**GPR 池**（Windows x64: rbx/rbp/rdi/rsi/r14/r15 是 callee-saved；r12 = canary、r13 = An 已占用）。
- int 驻留组的 def/use 直接读写 GPR，位运算零转换、零 canary。
- 只有在 GPR 不够时才退回帧槽。

### C. 字符串/ C 函数内联（免装箱）
- `"a" + n` 已有 `JS_WhaleConcatAtomInt` 快路；把常见的 `console.log` 之外形态（`str.length`、`+` 拼接链）尽量留在编译代码里。
- 评估把 `JS_WhaleObjFieldNum` 之类的短 helper 内联成几条指令（去掉 call 开销）。

## 验收
- 25/25 用例 `[bail-step]` 归零（或只剩确实无法编译的形态并写明原因）。
- 25 例 check 与 node/TCC 一致，`whale_test` 通过。
- bitops 明显缩小与 node 的差距（当前 124ms vs 22ms）。
- 数字全部记入 `notes/index.md` + `notes/current.md`。

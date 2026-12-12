<!-- flashsight-plan status:done seq:1 turn:1794305245455 -->
# 让 mix64 进入原生路径（i64.eqz 的展开收尾形状）—— 未达成，已回滚

## 结论

**目标未达成。** 找到了真正的规则违反，但没能构造出能验证它的用例，
按"没验证的 codegen 改动不提交"回滚。树停在 `25ea1a7`，分析写进
`notes/current.md <167> 补充 2` 与 `index.md <167c>`。

## 做到了什么（只是分析，不是代码）

反汇编 `temp/emccshift.wasm` 的真实 body（自 offset 375 起）后定位到：

```
  1 loop      bt=0x7e    ← 外层 loop 声明了 i64 结果类型
 42 loop      bt=0x40
136 br_if 0             ← 回边
142 br_if 1             ← 跳到外层 loop（在 depth 3，target 是外层 loop）
186 end                 ← 外层 loop 结束
187 local.get 0         ← 唯一一次 fall-through 交付结果
```

`emit_br`/`emit_br_if` 只看 `c->has_result`，对 `block`/`if`/`loop` 一视同仁地
要求栈上有个值，把栈底的值写进 `result_reg`。**但 wasm 里 `br` 到 loop 标签携带的
是 loop 的参数（clang 生成的为空），不是结果**——对 loop 目标不该弹任何值。

## 为什么回滚

1. 加了 `&& c->kind != 1` 后，`mix64` 的 `n=1..3 vs n=10` 分叉**一模一样**、
   普查计数**完全没变** —— 测试集里没有任何用例走这条路径，改对了也没有证据。
2. 放宽 `close_ctrl` 的"loop 带结果类型一律拒绝"那一半，用 `result_written` 标志
   判断是否已交付，但**这个标志太宽松**：不携带值的 `br` 也会置 1，于是
   "fall-through 没交付"不再报错，而那正是要拦的形状（sha256 那种"body 总从 br
   离开、类型仍写了结果"）。没有用例能证明或证伪。
3. 准则：错的代码比慢的代码糟得多。

## 验收状态

- `whale_wasm_test` 0 FAIL（停在 `25ea1a7` 的状态）
- `mix64` 仍走解释器（未达成）
- 无性能回退（本轮未改任何生效代码）

## 下一次的起点

**先构造能到达这条规则的最小模块**，而不是继续改 codegen。两次尝试都因自己手写
bytecode 的编码错误被 Node 拒绝，与翻译器无关：

- body 的 size 只算了 code 段，没算 local 声明段 → `section was shorter than expected`；
- `local.get; br 0` 之后 loop 的 result 留在栈上，而外层 block 没有结果类型 →
  `expected 0 elements on the stack for fallthru, found 1`。

正确形状：让 loop 直接是函数体的那一层（函数的 frame 是 kind 3，结果直接作为
返回值），或让外层 block 也声明同样的结果类型。以 offset 375 那份真实 body 为参考。

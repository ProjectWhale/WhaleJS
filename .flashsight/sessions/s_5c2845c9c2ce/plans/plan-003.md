<!-- flashsight-plan status:done seq:3 turn:1797083672305 -->
# 压测暴露的问题：wwx64 缺符号 + cf_switch 栈溢出

## 现状（`python temp/stress/run.py`，61 例）
```
cases=61 ok=48 wrong=2 fallback=11
WRONG: call_chain (wwx: undefined symbol 'IAT.JS_WhaleVarRefPval')
WRONG: cf_switch (wwx: 递归太深；堆栈溢出 0xc00000fd)
FALLBACK: call_many_args, closure_counter, closure_two, locals64, locals128, stmts512 (tcc+wwx)
          cf_ternary, cf_while, nest1..3 (tcc)
```
`call_chain` / `cf_switch` 是**真错误**（不是回退），优先级最高。

## 问题 1：`JS_WhaleVarRefPval` 未导出
`src/quickjs.c:4557` 定义，`src/whale_jit.h:440` 声明为 `JS_EXTERN`，但 `quickjs.c` 自己的定义处没有 `JS_EXTERN` 前缀——DLL 里没有导出表项，TCC 解析 wrapper 时报 `undefined symbol 'IAT.JS_WhaleVarRefPval'`。
这正是 `<259>` 记过的同一类错误（`JS_WhaleObjSlotNum` 漏 `JS_EXTERN`），说明**声明加了、定义漏了**是个会反复踩的坑。
- 修：定义处加 `JS_EXTERN`。
- 防复发：写一个脚本/检查，把 `whale_jit.h` 里所有 `JS_EXTERN` 声明的符号与 DLL 导出表比对，缺一个就报错。

## 问题 2：`cf_switch` 在 wwx64 下栈溢出
`switch (i & 3) { case 0..1..default }` 在循环里，wwx64 路径 `0xc00000fd`（栈耗尽）。
形态上像是**无限自递归**或**栈指针不还原**（prologue/epilogue 不配对）。要拿生成代码/反汇编确认是哪一种，不能猜。

## 做法
1. 修 `JS_WhaleVarRefPval` 导出；跑 `call_chain` 确认 wwx64 与 node 一致。
2. 定位 `cf_switch` 的栈溢出：先缩小到最小复现（去掉循环？去掉 default？），再看 wwx64 生成的机器码里 `switch` 的跳转表/比较链与 `sub rsp` 是否配对。
3. 修完重跑 61 例压测，`wrong` 必须为 0。
4. 剩下的 11 例 fallback 逐个看首个 `[bail-step]`，能修的修，确实是设计限制的写进 notes 并说明原因。
5. 全量回归：perftest 25 例 0 mismatch、`whale_test`、`whale_wasm_test`。

## 验收
- 压测 `wrong=0`；fallback 数量下降且每一例都有记录的原因。
- perftest 25/25、单元测试绿。
- 结论写进 `notes/index.md` + `notes/current.md`。

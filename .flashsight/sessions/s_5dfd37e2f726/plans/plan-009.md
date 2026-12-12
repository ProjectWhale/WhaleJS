<!-- flashsight-plan status:done seq:9 turn:1794596700444 -->
# props_diff 的 `mod` bail：定位完成（<239>），未修

## 目标

`<238>` 的基线里 `props_diff` 是 six 组失败中最"独立"的一组，判断它是最小切口并先行诊断。

## 结论：`<238>` 的猜测前半句是错的

我以为原因在 `sp=3` 时缺类型。**不是。**`WHALE_SP_DBG` 显示 bail 处三个栈槽是
`3,3,7`（`WHALE_T_SELF` / `WHALE_T_ICONST`），没有任何 `UNKNOWN`。`sp=3` 也是正常的
——`makeProps` 的 callee 还在栈上（`makeProps(r % 97)` 会先压 callee）。

真正原因：**`whale_var_ref_feeds_call` 的 48 条指令盲扫窗口越界**。

```c
int k = pos + sz;
while (k < len && n < 48) {        /* 从不检查操作数栈 */
    if (whale_is_call_op(pc[k])) return 1;
```

`r` 在 `r % 97` 里是纯数值操作数，但它后面 3 条指令处就是 `makeProps` 的 `call1`，
于是 `r` 被标成 `WHALE_T_SELF`，`mod` 拒绝整个单元。

## 证据（三个对照，可复现）

| 用例 | 形状 | 结果 |
|---|---|---|
| `temp/vr_a.js` | `mk(i % 97)` | **bail** at mod（`%` 后跟 `call1`） |
| `temp/vr_b.js` | `s += i % 97` | 编译（`%` 后无调用） |
| `temp/vr_c.js` | `Math.max(i % 97, 0)` | 编译（`%` 后跟 `call_method`，不在 `whale_is_call_op` 列表） |

诊断输出 `[vr] pos=46 idx=5 feeds_call=1` 直接指认 `r`（var_ref 5）。

## 为什么没修

判据被三处共用（`7609`、`7631`、`12265`），决定**每一次闭包读取的类型**。
正确修法是按 `quickjs-opcode.h` 的 `n_pop`/`n_push` 跟踪栈深度而不是扫固定窗口，
但要同时满足两个反向约束：窗口 12 太窄（`createElement(i % 5, {...})` 漏判）、
48 太宽（跨越 `mod` 吃掉了操作数）。属于全量路径，必须先有 perftest 逐例 check 对照。

## 验收（本轮，无代码改动）

| 项 | 结果 |
|---|---|
| 诊断代码 | 已 `git checkout` 撤销，工作树干净 |
| `chk.js` 11 例 | 全 match |
| perftest 25 例 | exit=0，无 CHECK MISMATCH |
| `whale_test` / `whale_wasm_test` | ok |

## 待你决定

1. **`feeds_call` 改栈深度跟踪**——一处判据、三处共用、全量路径。要你点头才动。
2. wwx64 仍是 opt-in。
3. `<238>` 基线的其余五组（对象槽 8/13、`array_from`、`call1`/`call3`）都还没碰。

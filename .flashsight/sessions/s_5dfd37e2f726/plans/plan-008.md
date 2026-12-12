<!-- flashsight-plan status:done seq:8 turn:1794596431379 -->
# x_mix 编译失败：已修（<237>），并记录覆盖率基线（<238>）

## 已完成

### 根因与修法（commit `a8440e8`）

`fold_toint32` 的 IBIT 分支无条件 `fold_inline(k)`，前提是"IBIT 的待求值
表达式是裸 int"。这只对**未物化**的槽成立：`_wsv[]` 与 `_wv<n>` 都是
`double` 数组，物化后槽里住的是 double lvalue。`x_mix` 的生成 C：

```c
_wsv[1] = ((int)(...) | (int)(...));           // 合法
return ((double)((int)(long long)(_wsv[0]) ^ _wsv[1]));   // int ^ double
```

修法：IBIT 分支内按 `whale_vmat[k]` 分叉，物化过的补 `(int)(...)`。

### 前三次归因全错（<234>/<235>/<236>）

三次都是读源码推测；第四次先拿到生成的 `temp/gx/whale_jit_core_4.c`
再读，一次就定死。分层的第一刀是 `WHALE_JIT_DUMP=1` 看 `gen_ok`：
`gen_ok=0` 是生成器放弃（`WHALE_JIT_FAILSRC` 刻意不落盘），
`gen_ok=1` 才是 TCC 报错。

### 覆盖率基线（<238>，无代码改动）

13/25 个 case 仍回退，每个恰好 1 个单元。首要 bail 分六组，
其中 `push_atom_value`(10362) + `get_field2`(11068) 占 8/13，是同一个
`WHALE_CALL_BASE == WHALE_OBJ_MAX == 15` 的结构性上限。

**<237> 不动这个数字**：`x_mix` 的形状不在任何 perftest case 里，它的收益
只在 `temp/xm2.js` 探针上得到证明。"修了一个编译失败"与"覆盖率提升"是
两件要分开量的事。

## 验收

| 项 | 结果 |
|---|---|
| `x_mix` 编译 | 成功（之前 core_4/5/6 三单元全失败） |
| `x_mix` 数值 | `20000700000` / `6` / `296`，与 node 一致 |
| `chk.js` 11 例 | 全 match（已修假通过：引擎名解析不到时 `'?' === '?'`） |
| perftest 25 例 | 无 `CHECK MISMATCH`，exit=0 |
| `whale_test` / `whale_wasm_test` | ok |

## 待你决定（未动）

1. wwx64 仍是 opt-in（`WHALE_WWX64=1`）。11 个 case 达到或反超 TinyCC，
   但改默认会改变所有用户的行为。
2. 下一轮切入点建议：`props_diff` 的 `mod`（`sp=3` 缺类型，不碰对象槽）
   → `objshape` 的 `array_from` → 再算"抬到 31 还剩几个 case"。

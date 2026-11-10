
<182>(试过并回退): **`(c ? 1 : 0) == 0` → 直接发条件，能正确生成但没有可测收益**。按 `<181>` 的线索动手，做法（这次是对的）：在 `if_false/if_true` 的 `fold_mark()` 之后检测 `whale_expr_is_bool01(sp-1)`（末尾四个 token 是 `? 1 : 0`），命中时临时把 `whale_vexpr[k].len -= 4` 再走正常路径，外面用 `wt('(')` + `wt('!')` + `fold_inline` 包裹——**全部走 `wt()`/`fold_inline`**，因为上次失败正是因为混用了 `JS_WhaleTokPush`（它绕过 fold sink 记账，导致 token 顺序错乱，生成出 `if ! typedef union {`）。**结果**：`bitops` 生成的 C 里 `? 1 : 0` 从 1 处降到 **0**，循环体从

```c
if ( ( ( ( ( ( I2 ) & 1 ) ) == 0 ) ? 1 : 0 ) == 0 ) goto L51 ;
```
变成
```c
if ( ! ( ( ( ( ( ( I2 ) & 1 ) ) ) == 0 ) ) ) ) goto L51 ;
```

少一层三元和一次比较。25 个 check 全一致、`whale_test`/`whale_wasm_test` 全过。**但性能零收益**：`bitops` 的低方差探针两次都是 `best=7`（perftest 的 128 vs 131 是噪声），`sieve` 两次都是 `best=2`。省下的那一层被乱序执行吸收了。**回退**——`<167c>` 立的规则是"没验证的 codegen 改动不提交"，这次验证了正确性但没有验证收益，留着只增加 diff。**教训**：`? 1 : 0` 这种"明显冗余"看起来该省，但在现代 CPU 上一条比较+选择几乎免费；真正贵的是 `bitops` 那三处里的另外两处——`(int)(long long)` 的两次转换和 `_wv1` 的重复计算。

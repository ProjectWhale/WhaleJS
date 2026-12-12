<!-- flashsight-plan status:done seq:6 turn:1794342490085 -->
# TinyCC 路径的死分支 —— 已解决，`sieve` 121 → 69ms

## 结论

生成器会发出 `if (c) goto L; L:` 这种自跳（`L` 就是紧邻的下一条语句）。
跳与不跳等价，但 `c` 是一次 helper 调用，`sieve` 的内层循环每元素付一次
`JS_WhaleObjSlotIsNil`。去掉后：

- `sieve` 生成 C 里的自跳 **4 → 0**
- `sieve` 单次 `best` **5ms → 2-3ms**（1.7x），perftest **121 → 69ms**
- `props_diff` 26 → 19、`object` 40 → 35、`string` 16 → 13、`objshape` 143 → 139

## 做法

判据用**输出长度**，不是字节码距离：

- 发出 `if...goto` 时记下 `whale_selfjump_before / after`（token 流长度）和 `tgt`
- 发出 `L<tgt>:` 时若 `*whale_out_len == after`，说明中间**什么都没输出**，
  那条 goto 一定是流的最后一个东西 → 截断回 `before`
- 长度单调递增，所以匹配成功即证明没有夹带，不会误删

## 关键教训

**第一次尝试用的是 `tgt == pos + sz`，一个都抓不到**：`tgt` 与 `pos` 之间
可以隔着几条不产生输出的指令。改完自跳仍是 4 处、`sieve` 从 121 变 172，
差点当成"回归"——重测发现 167~186 是另一批噪声。

**没有低方差度量时，既看不见收益也看不见回归。** 这个 case 的单次数字
波动 ±25%（同一二进制 122/125/128/130/174）。先做
`temp/sieve_lowvar.js`（40 次取最小值，稳定到 `best=5` 三次一致），
改动才变得可验证。

## 验收

- 25 个 perftest 的 check 与基线逐条一致
- `whale_test` / `whale_wasm_test` 通过（含 `WHALE_WWX64=1`）
- `fib` / `loop_sum` 用 40 次最小重测确认是噪声（loop_sum best 107 vs 108）

## 待你决定

wwx64 现在接管的 11 个 perftest case **全部达到或反超 TinyCC**（fib 91→60、
arith 99→65、minmax 61→48 等），但它仍是 opt-in（`WHALE_WWX64=1`）。
把它变成默认会改变所有用户的行为，我没有动——需要你确认。
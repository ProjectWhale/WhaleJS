
<180>(定位，未做): **`bitops` 循环体里的三处冗余，以及 `(int)(long long)` 的来源**。生成的核心循环体（`temp/bit.c`）长这样：

```c
L4 : if ( !( I1 < A0 ) ) goto L55 ;
I2 = ( int ) ( I1 & 255 ) ,
_wv0 = ( double ) ( ( int ) ( long long ) ( L0 ) ^ ( I2 << 3 ) ) ,
L0 = ( ( int ) _wv0 | ( I2 >> 1 ) ) ,
_wv1 = ( ( ( int ) _wv0 | ( I2 >> 1 ) ) + ( double ) ( ( int ) I2 % 7 ) ) ,
L0 = ( double ) ( ( int ) ( long long ) ( _wv1 ) & 65535 ) ;
if ( ( ( ( I2 & 1 ) == 0 ) ? 1 : 0 ) == 0 ) goto L51 ;
L0 = L0 - ( ( ~ I2 ) & 15 ) ;
L51 : I1 = I1 + 1 ; goto L4 ;
```

① **`(int)(long long)(x)` 的来源**在 `to_int32` 的发射（`whale_jit.c` 约 3232）：值是 `WHALE_T_I32`/`ICONST` 时发 `(int)(x)`，是普通 `WHALE_T_NUM` 时发 `(int)(long long)(x)`——后者是 double→int64→int 两趟转换，x64 上是 64 位操作。`L0` 在这里退化成 NUM：`L0 = L0 - ((~I2) & 15)` 是减法，把前面 `& 65535` 挣来的 I32 拉回去了。**改法**：让 `wn_bin` 的 I32/IBIT 传播对 `WB_SUB` + 非负操作数也成立，或至少在 `L0 - (x & 15)` 这种「I32 减一个小的非负整数」上保留 I32。动的是类型推导核心，风险中等。

② **`(int)_wv0 | (I2 >> 1)` 被算了两遍**（`L0 =` 和 `_wv1 =` 各一次）——缺 CSE。生成器把源 JS 的两条语句折成一条逗号链时各算各的。

③ **`((I2 & 1) == 0) ? 1 : 0` 又和 0 比一次**（见 `<179>`）。

**三处都只是常数因子，解释不了 node 的 14ms vs 这里的 135ms（10 倍）。** 下一步该做的是**逐 case 的基线工具**：把生成的 core 抽出来，补 stub 后单独用 gcc -O2 编译运行（`<172>` 对 fib 手做过一次：生成 core 经 gcc 是 17ms、经 TinyCC 是 80-104ms），这样每个 case 都能拆成「代码形态的成本」和「TinyCC 编译质量的成本」两项。有了它才知道 10 倍里有多少该找 TinyCC、多少该找生成器。

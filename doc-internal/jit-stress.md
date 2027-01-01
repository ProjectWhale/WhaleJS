# JIT 应用场景回归测试

```sh
python tests/stress/verify.py build/linux/x86_64/release/whalejs
```

Python 仅用标准库。在独立进程中依次运行 Node、`WHALE_JIT_SKIP=*`、默认 JIT、`WHALE_JIT_HOT=1`。禁用路径用来识别解释器本身的差异，最后一组提前触发函数编译，以覆盖第一个参数形状和长期观测形状不同的情况。比较时包含分段校验和、有效记录数和清理计数。每个进程独立限时。CI 不按执行速度打分。

两个负载分别模拟订单事件批处理和模块化的视图渲染。数据量固定，无随机源、时钟和外部 I/O。

* `events.js` 反序列化批量 JSON，交替处理普通数组与自定义迭代器，访问可选字段，校验输入，捕获无效事件，在 finally 中记账。聚合结果与遍历、异常、清理次数一起判定，防止重放有副作用的帧仍得到碰巧正确的总数。再给已预热的累加器一个只能消费一次的 generator，验证数字变为字符串时也不会丢掉已经消费的前缀。
* `views.js` 模拟模块加载器通过 direct eval 安装读取局部量的格式化规则。组件按变化的属性生成列表并过滤、映射、渲染。检查模板内容、闭包捕获和每个批次的输出。

验证时打开 `WHALE_JIT_VERBOSE`。即使程序最终输出正确，只要日志含 TinyCC 报错或非法 token，测试也失败。单纯的资格拒编可由解释器安全接管，汇报其数量，`--strict` 可要求连这类回退也为零。出现回归时按脚本和运行模式单独复现，用 `WHALE_JIT_ALLOW_FIRST` 缩小首个错误编译，再用 `WHALE_JIT_DUMP`、`WHALE_JIT_SRC_DUMP` 查看对应的字节码和生成代码。

## 旋转循环的两条边

对 `for (const [account, balance] of balances)`，发码器先生成 continuation，再生成循环体。循环体末尾补出的 goto 和真实的 goto 都必须让局部变量回到目标快照所使用的存储位置。否则局部变量最初在 double 中，循环体却把合计写到 JSValue 槽，最终仍返回 0。对可能由迭代器值改变类型的累加器，在第一次 next 之前把它放入稳定的 JSValue 槽。如果迭代器已经推进，再因为一次非数值结果从头解释，会丢失一次性迭代器已读的记录。

## x64 预热时的临时标签表

`ww_emit_all` 在生成机器码时分配 `WWEmit.label_code`，用来回填分支偏移。该函数返回后，调用方 `whale_wwx64_try` 立即释放标签表，覆盖发码成功和中途失败两条路径。已发布的代码页独立持有机器码。

在 Linux x86-64 上启用 JIT，以 `-fsanitize=address,undefined -fno-omit-frame-pointer` 编译和链接测试程序，运行 `whale_ts_test --simple`。其中 `simpleSquare` 的类型预热会触发数值函数编译。保留 LeakSanitizer 检查，确认进程退出时没有来自 `ww_emit_all` 的泄漏。

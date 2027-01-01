# TypeScript 变量信息与编译入口

`JS_WhaleTSParseSimple(ctx, source, len, filename)` 在进程内检查小型 TS 脚本，
擦除类型，调用 QuickJS 的 compile-only 解析器，并返回已经附加参数和局部
类型信息的 JSValue。返回值按普通编译结果管理。失败返回 JS_EXCEPTION，
成功后可交给 JS_EvalFunction（消耗引用）或离线编译器。此过程不执行脚本。

完整前端或 JSON 输入可先得到 JSWhaleTSResult，再调用
`JS_WhaleTSCompileBytecode(ctx, &ts, filename, eval_type)`。eval_type 只接受
JS_EVAL_TYPE_GLOBAL 和 JS_EVAL_TYPE_MODULE。模块使用运行时已注册的加载器。
编译成功或失败都可立即释放 ts。

两个前端都在 JSWhaleTSResult.locals 中给出变量名、所在函数和推断的运行时
类别。JSON v1 的 locals 可省略。owner 为 null 表示顶层声明，其他情况使用
具名函数或方法名。局部变量和原有的参数 hints 分开，参数数量限制不影响局部
变量。变量类型只提供信息，不作为消除动态检查的依据。

引擎将唯一匹配的局部绑定映射到实际字节码槽，函数重名、同名变量遮蔽、
找不到局部槽时舍弃该条提示。顶层变量可能在全局对象或模块环境中，此时
slot 为 -1。JS_WhaleGetLocalTypes 返回记录数和只读数组，owner 指定目标函数，
传 NULL 查询输入本身。数组及其名字原子由该字节码持有。函数被实例化后也
可以直接查询。JSWhaleFuncInfo 在 JIT 和 AOT 编译期间提供同一个视图。
这些类型和参数提示只随内存中的编译结果存活，不改变 QuickJS 二进制格式。
若要持久保存类型结果，保存前端 JSON 并在加载后重新编译。

```c
JSValue code = JS_WhaleTSParseSimple(ctx, source, len, "invoice.ts");
if (!JS_IsException(code)) {
    const JSWhaleLocalInfo *locals;
    int count = JS_WhaleGetLocalTypes(ctx, code, "total", &locals);
    for (int i = 0; i < count; ++i) {
        const char *name = JS_AtomToCString(ctx, locals[i].name);
        if (name)
            printf("%s %d %d\n", name, locals[i].slot, (int)locals[i].type);
        JS_FreeCString(ctx, name);
    }
    JS_FreeValue(ctx, code);
}
```

用 whale_ts_test 和 whale_ts_test --simple 验证编译阶段无副作用、类型查询、
前端释放后及闭包实例化后的生命周期、无效输入和歧义处理。

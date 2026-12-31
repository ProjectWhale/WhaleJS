# WhaleJS扩展：Typescript和AOT

> bun1.5带来了AOT功能，WhaleJS解释器可以学习

WhaleJS可以加扩展，并且WhaleNode作为Node-compatiable运行时对Typescript是有现实需求的。

## 扩展1（已实现）：wasm

这个扩展已实现。

## 扩展2：Typescript

这个扩展需要支持完整（而不是仅类型擦除）的Typescript功能。需要的功能如下：

- 解析Typescript并获得类型信息
- 允许WhaleJS本体通过解析的类型信息启发式JIT（传入类型信息，将其作为类型预热而不是纯运行时收集）
- 对类型体操至少有限的支持：Typescript的类型系统图灵完备，如果要完整支持代价太大，选真正常用的子集实现，未实现的部分略过

## 扩展3：AOT

这是项目目标曾经删除的东西。现在加了回来，主要是利用JIT功能和**Typescript扩展提示的类型**将代码预编译为高效native代码。

- 自带基于tcc的交叉编译器和链接器
- 允许调用外部GCC
- 支持源文件输出，输出C和h文件
- 这部分有部分代码在主体中实现，可以移到扩展中

扩展之间需要相互兼容，同时不相互依赖。
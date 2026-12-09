# 解释器

- `chime`：已构建的 macOS 通用二进制（arm64 + x86_64）；
- `源码/单文件版/chime.c`：全部实现集中在一个文件；
- `源码/模块版/chime.c`：解释器核心，浏览器界面在 `前端-终端浏览器/浏览器/源码/终端界面.c`；
- `构建与移植.md`：构建、通用二进制、Linux/Windows 移植说明。

两个源码版本功能一致，自检都是 46 项：

```bash
./chime selftest
```

构建：

```bash
cc -std=c11 -O2 -Wall -Wextra 源码/单文件版/chime.c -lm -o chime
cc -std=c11 -O2 -Wall -Wextra 源码/模块版/chime.c -lm -o chime
```

模块版编译时必须保留前端浏览器源码的相对路径。生成的 `chime` 是独立可执行文件，运行时不需要浏览器源码或任何界面资源。

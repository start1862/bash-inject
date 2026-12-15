# bash-inject

给 Termux 的 `bash` 做**追加式二进制注入**，为它加一套可热插拔的插件系统，
并附带一个插件管理器 `tpm`。

注入后的 bash 在启动时会扫描插件目录，加载所有合法插件；插件可以在
shell 的几十个关键节点（启动、读命令、解析、展开、执行、作业控制……）
上挂钩，改写输入、输出与流程。

> **本仓库不包含任何具体插件。** 插件应当由使用者自行编写。
> 仓库只提供注入框架、注入器与插件管理工具。

---

## 一、它做了什么

1. **注入器**（`injector/binject.cpp`）把一个位置无关的目标文件
   （`core.o`）追加到宿主 ELF 的尾部，新增两个可加载段，并改写
   program header 让它成为合法 ELF。
2. **注入核心**（`core/core.c`）是被注入的那段代码。它负责：
   - 在 bash 的若干函数入口 / 指令中点埋放跳转（thunk）；
   - 启动时扫描插件目录，`dlopen` 每个文件并用 `dlsym` 找
     `trans_plugin_dispatch` 符号来决定是否接纳；
   - 把每个 hook 事件分发给所有订阅了该事件的插件。
3. **插件管理器**（`tpm/tpm.c`）负责插件的安装、启停、升级、卸载，
   以及插件源（索引）的注册与刷新。

注入后的 bash 与原生 bash **行为完全一致**，只是多了插件能力。
不装任何插件时，它的输出与原生 bash 逐字节相同。

---

## 二、设计要点

### 追加式，不改动原有内容

注入器不修改宿主 ELF 里任何已有字节（除了 `e_phoff` / `e_phnum` /
`e_shoff` 三个头部字段和第一条 program header）。所有新代码都放在文件
尾部新增的段里。这意味着：

- 原始 bash 的所有代码地址、数据地址全部不变；
- 出问题时的回退路径清晰——直接用原生 bash 即可；
- 多个版本可以共存对照。

### 只处理真正需要的重定位

AArch64 上的 PIC 代码只会用到少数几种重定位类型。注入器实现了：

| 类型 | 编号 | 说明 |
|---|---|---|
| `ADR_PREL_PG_HI21` | 0x113 | `adrp` 的页地址高位 |
| `ADD_ABS_LO12_NC` | 0x115 | `add` 的页内偏移 |
| `ADR_PREL_LO21` | 0x112 | `adr` 的 21 位字节偏移 |
| `LDST8/16/32/64/128_ABS_LO12_NC` | 0x116/0x11c/0x11d/0x11e/0x12b | 访存的页内偏移 |
| `JUMP26` / `CALL26` | 0x11a/0x11b | `b` / `bl` |

遇到其它类型**直接报错终止**，不会把一条"指向不存在字节"的重定位
写进产物。落盘前还有一道强制校验：被任何重定位引用的 section 都必须
已经安排好虚拟地址，`.bss`(NOBITS) 被引用同样直接失败。

### 跳板（thunk）如何不破坏原语义

把站点处的指令改成 `b <thunk>` 之后，thunk 必须负责：

1. 保存 `x29/x30` 与 `x0..x15`（AAPCS 下调用者可见、可能被改的寄存器）；
2. 依次调用订阅了该事件的插件；
3. 恢复寄存器；
4. **按原指令的语义**把控制权交还 bash。

第 4 步是正确性的关键，原指令是 `bl` / `b` / `b.cond` / `cbz` / `tbz` /
普通指令，处理方式各不相同；函数入口处还要把被覆盖的指令原样搬到
thunk 里重放，再跳回入口之后。这些细节在 `core` 与 `injector` 里
都有逐条实现。

---

## 三、插件目录与索引

| 路径 | 用途 |
|---|---|
| `$PREFIX/lib/bash/trans-plugins/` | 插件存放目录 |
| `$PREFIX/lib/bash/tpm.txt` | **自动生成**的插件索引，勿手工编辑 |
| `$PREFIX/lib/bash/tpm.d/installed.txt` | 已安装记录 |
| `$PREFIX/lib/bash/tpm.d/sources.txt` | 已注册的插件源 |
| `$PREFIX/lib/bash/tpm.d/cache/<源名>.txt` | 各源索引的本地缓存 |

### 加载规则

插件目录里的条目，**唯一**的跳过条件是文件名以 `.disabled` 结尾。
其余条目不管什么后缀（甚至没有后缀）都会被尝试 `dlopen`，
能否加载取决于文件内部是否导出了 `trans_plugin_dispatch` 符号。

这条规则的副作用要记住：**放备份文件必须加 `.disabled` 后缀**，
否则会被当成插件重复加载。

`tpm enable` / `tpm disable` 就是通过增删 `.disabled` 后缀实现的，
与加载器的判据完全对齐。

### 索引是派生文件

`tpm.txt` 的内容是"所有已注册源里各插件文件的链接汇总"，由 `tpm`
自动生成：`sources.txt` 提供每个源的 base 地址，各源缓存里的相对路径
按 base 展开成绝对 URL，连同 `#source=<源名>` 标注一起写入。
源增删或刷新都会触发重建。

---

## 四、构建

构建脚本会自动识别运行环境：**在 Termux 里直接跑最省事**，它自带
`clang` 与 `g++`，产物天然就是 Android 原生 PIE，不需要任何交叉工具链。

### 方式 A：在 Termux 内原生构建（推荐）

```bash
pkg install clang
export BASH_ORIG=$PREFIX/bin/bash      # 或 ~/bash_orig
./build.sh
```

脚本检测到 `$PREFIX/bin/clang` 就用它编译 `core.o` 和 `tpm`，两步都不会
碰到 glibc / seccomp 那一类问题。

### 方式 B：在 x86_64 Linux 上交叉编译

需要 clang 与 Android NDK：

```bash
export NDK=/path/to/android-ndk       # 或设 CCD_TPM 指定包装器全路径
export BASH_ORIG=/path/to/original/bash
./build.sh
```

产物在 `build/`：

- `binject` —— 注入器（在构建机上跑）
- `core.o` —— 注入核心（aarch64 PIC 目标文件）
- `tpm` —— 插件管理器（Android aarch64 可执行文件）
- `bash-new` —— 注入后的 bash

可用环境变量：

| 变量 | 默认值 | 说明 |
|---|---|---|
| `BASH_ORIG` | 必填 | 原始未注入的 bash |
| `CC_CORE` | 自动探测 | 编译 `core.o` 的 aarch64 编译器 |
| `TARGET` | `aarch64-linux-android` | `--target` 三元组 |
| `CCD_TPM` | 自动探测 | 编译 `tpm` 的编译器全路径 |
| `NDK` | 自动探测 | Android NDK 根目录（仅交叉编译时需要） |
| `CXX_HOST` | 自动探测 | 编译注入器的宿主 C++ 编译器 |
| `OUTDIR` | `./build` | 产物目录 |

### 关于字节一致性

不同的 clang 版本生成的机器码会有细微差别，产物的哈希因此不同，功能等价：

| 环境 | `.text` 大小 | `bash-new` sha256 |
|---|---|---|
| clang 18（容器交叉） | 0x2c20 | `52c925dc2e0b3358662e1b7d8b6f65bce67a3a61ce96df8be732cc85e8aa3110` |
| clang 21（Termux 原生） | 0x2b34 | `6d3da41e7e4e6802831319b1ab99f5231a7a0bcf6172795555e7f74cfa6131fc` |

两侧产出的 `tpm` 在 Termux clang 下与 NDK 包装器下**逐字节相同**
（`sha256 = 0d7599a7a110a22c260a147e18ce24a7d0168b4bd53b78e6bc83a170fe97dff4`，
29856 字节）。要逐字节复现某个哈希，必须用同版本 clang + 同样的 `TARGET`。

### 为什么不要用 GNU 交叉 gcc 编 tpm

`tpm` 是跑在 Termux 里的 Android 原生进程。用 `aarch64-linux-gnu-gcc`
（哪怕加 `-static`）编出来的 glibc 静态产物在 Android 上会被 seccomp
拦截，一运行就报 `Unknown signal 31`（SIGSYS）直接崩掉。它必须链
`/system/bin/linker64`，也就是用 Android 的 clang（Termux 原生或 NDK
包装器）。构建脚本只会自动探测这两者，不会退回 GNU 交叉 gcc；如果你
手动用 `CCD_TPM` 指定了 GNU gcc，脚本不会拦你，但产物在手机上跑不起来。

### 关于 `TARGET`：它会影响生成的机器码

`--target` 三元组决定 clang 的默认 CPU 调度模型，进而影响寄存器分配、
常量池选择与部分内联决策。同一份 `core.c`，仅把三元组从
`aarch64-linux-android` 换成 `aarch64-linux-gnu`，`.text` 就会差 20 字节：

- `aarch64-linux-android`：`.text` = 0x2c20（11296 字节）
- `aarch64-linux-gnu`：`.text` = 0x2c0c（11276 字节）

具体表现为 `ensure_init` 从 2692 变 2672 字节，`"/dev/pts/"` 这个 8 字节
常量由 `.rodata.cst8` + 单条 `ldr d0` 变成 4 条 `movk` 立即数拼装。
两者功能都正常，但注入产物的字节不同。若要复现发布版的字节，
请保持 `TARGET` 与 `-fno-addrsig` 不变。

---

## 五、部署

```bash
# 注入后的 bash 直接覆盖安装。注意 Termux 下正在运行的 bash 无法直接覆盖，
# 先拷到临时文件再原子替换，避免 "Text file busy"
cp build/bash-new $PREFIX/bin/bash.new
chmod 755 $PREFIX/bin/bash.new
mv -f $PREFIX/bin/bash.new $PREFIX/bin/bash

# 插件目录
mkdir -p $PREFIX/lib/bash/trans-plugins

# 插件管理器
cp build/tpm $PREFIX/bin/tpm
chmod 755 $PREFIX/bin/tpm
```

---

## 六、tpm 用法

```
tpm install <url> [name]     从 URL 安装（也可直接给本地路径）
tpm install <name>           从索引安装
tpm list                     列出已安装插件
tpm enable  <name>           启用
tpm disable <name>           禁用
tpm remove  <name>           卸载
tpm upgrade                  升级全部已装插件
tpm source add    <name> <url>   注册插件源
tpm source update [name]         刷新源索引（不带名字则刷新全部）
tpm source remove <name>         移除源
tpm source list                  列出源
```

名字容错：`foo`、`foo.so`、`foo.so.disabled` 三种写法等价。

### 安全约束

- 安装前必须通过两道检查：ELF 魔数，且文件内能搜到
  `trans_plugin_dispatch` 字符串（与加载器 `dlsym` 的判据一致）。
- 插件名只允许 `[A-Za-z0-9_.+-]`，显式拒绝 `.` 与 `..`，杜绝路径穿越。
- 下载走 `fork + exec` 调用 curl，不拼 shell 字符串，避免 URL 注入。
- 落盘一律"临时文件 + rename"，失败不留半个插件。
- 安装/升级保留原有的启用状态。

---

## 七、注意事项

- **只支持 AArch64 / ELF64 小端。** 其它架构需要在注入器里补对应
  的重定位处理。
- 注入器依赖 `core/meta/` 下的四个元数据文件
  （`pltmap.json`、`syms.json`、`hooks_map2.json`、`midpoints5.json`），
  它们描述了目标 bash 里的符号地址与插桩站点。**换一个 bash 版本就必须
  重新生成这四个文件**，否则会注到错误的地址上。
- **hook id 是 32 位的 `0xGGNNNN`**：GG 是分组（1 字节），NNNN 是组内序号
  （**2 字节**，每组 65536 个）。跳板（thunk）装载 id 时，低 16 位用
  `movz`，高 16 位非零时再补一条 `movk`；旧 id（<=0xFFFF）仍只发一条，
  产物字节与改造前完全一致。0x16xx 组即为此格式的实际用例
  （如 `HOOK_DEEP_TOP_CLEANUP = 0x160001`）。
- 插件每个订阅表的容量是 `MAXSUB`（当前 256 个 id/插件），与 id 位宽
  无关；`core.c` 里 `g_sub[MAXP][MAXSUB]` 位于 `.trans_bss`，调大
  `MAXSUB` 会直接改变产物大小与哈希（0x16 组落地后 `bash-new` 为
  1355280 字节）。
- 本项目的正确性验证方式是**逐字节比对**：同一份输入、同一份元数据，
  注入产物必须完全一致。修改注入器后务必做这个比对。

---

## 八、许可

MIT

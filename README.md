# 麒麟快搜 · KySearch

面向银河麒麟（UKUI/Qt）的 Everything 风格文件秒搜工具。Linux 没有 NTFS 的
MFT/USN Journal，本项目用 **并行 `openat`/`fstatat` 扫描 + v5 树状内存索引 + 实时监控三级降级链**
逼近 Everything 的体验，并针对中文场景提供 **拼音模糊音归一化搜索** 与 **全文内容搜索**。

## 下载安装

**[⬇ 最新 Release 下载](https://github.com/caojinlin/kysearch/releases)** ·
[直接下载 kysearch_0.3.0_amd64.deb](https://github.com/caojinlin/kysearch/releases/download/v0.3.0/kysearch_0.3.0_amd64.deb)

```bash
# 麒麟 V10 / Ubuntu（x86_64）安装：
wget https://github.com/caojinlin/kysearch/releases/download/v0.3.0/kysearch_0.3.0_amd64.deb
sudo dpkg -i kysearch_0.3.0_amd64.deb && sudo apt-get install -f -y

# 启用实时索引守护进程（推荐）：
systemctl --user enable --now kysearch
loginctl enable-linger $USER     # 注销后仍保持索引（可选）

kysearch-gui                     # 默认自动探测 kysearchd（在线即连实时索引，否则降级本地快照）
# 也可显式指定：
kysearch-gui --remote            # 强制连接守护进程（含断线自动重连）
kysearch-gui --local             # 强制本地快照模式
kysearch-gui --toggle            # 单实例唤起/隐藏（适配 Wayland / UKUI 全局快捷键）
```

或从源码构建（依赖与多架构说明见 [docs/ADAPTATION.md](docs/ADAPTATION.md)）。

## 功能全景（v0.3.0：Phase 1–3 优化与现代 3 栏 UI 全部交付）

| 能力 | 说明 |
|---|---|
| 即时搜索 | 输入即出（防抖 + worker 线程异步，百万项不卡 UI） |
| **相关性默认排序** | 非正则查询默认按 **精确(100) > 前缀(80) > 子串(60) > 拼音全拼(40) > 首字母(20)** 排序；点击表头可切换全量列排序 |
| **搜索方式与通配符** | 子串 / 多词 AND / 大小写 / 全字 / 全路径 / **通配符（`*`、`?` 线性匹配 + 倒排加速）** / **正则（RE2 零拷贝）** |
| **布尔运算** | `a \| b`（OR）、`!a`（排除）、`( )` 分组，与过滤器自由组合 |
| **过滤器与常用别名** | `ext:` `size:>10mb` `dm:today\|7d\|A..B` `type:` `path:`，以及 **`file:` / `folder:` / `dir:`** 快捷别名（支持 `folder:docs` 联合匹配） |
| **中文拼音归一化** | 全拼 + 首字母 + 多音字组合 + **索引期/查询期同步模糊音归一化（`zh/z` `ch/c` `sh/s` `l/n` `h/f`）**，`pname` 内存降低 ~63% |
| **全文内容** | `content:关键词`，SQLite FTS5 trigram，事件驱动 + mtime 跳过 + 大小写无关扩展名识别 |
| **实时监控与热插拔** | **多挂载点 L1 `fanotify`（`fsid2mountfd_`）** → L2 `inotify` → **L3 流式增量差异对账**（无 2× RSS 峰值）；可选 `/proc/mounts` **外接存储（U 盘/移动硬盘）热插拔感知**（`auto-index-removable`） |
| **守护进程与 SEARCH2 IPC** | `kysearchd` + Unix socket（`0600` + `SO_PEERCRED`）；**`SEARCH2` 协议支持 `req_id` 防串包、服务端全量排序、真实总数、滚动分页、`poll` + 60s `PING` 长连接保活**（同时向后兼容旧 `SEARCH`） |
| **D-Bus 生态** | `org.kysearch.Daemon`（Search/Ping），线程安全快照读取，供 UKUI 搜索面板等集成 |
| **现代 3 栏浮卡 UI** | Spotlight/Fluent 风格顶栏（40px 圆角搜索框 + 模式开关 + 水平 10 分类胶囊条）+ 3 栏可折叠浮卡（左侧结果分布 / 中央虚拟表格 / 右侧文件头卡+预览）+ 亮/暗双主题 |
| **高亮/图标/拖拽/预览** | `HighlightDelegate` 关键词高亮 + 扩展名缓存文件图标 + `text/uri-list` 拖拽导出 + **后台线程异步预览**（文本/主流代码后缀/图片/可选 `pdftoppm` PDF 首页预览） |
| **托盘与全局热键** | 零空转 `poll()` X11 热键（Ctrl+Alt+K）+ **`--toggle` 单实例 IPC**（Wayland/UKUI 通用）；托盘单击唤起、右键快捷过滤/主题/状态/自启/设置 |
| **重复文件与导出** | `kysearch-cli dup` 三级哈希去重；CLI `--csv PATH` / GUI 菜单全量 CSV 导出 |
| **快照 v5 与高性能结构** | **`KYS5` `parent_id` 目录树**（`kFlagLowerSame` 复用小写名）+ 开放寻址 `PathSlot` 精确大小写路径表 + **65536 定长 CSR 2-gram 倒排（O(1) 寻址 + 两趟无桶 `finalize()`）** + Linux `openat`/`fdopendir`/`readdir`/`fstatat` 并行扫描 |
| 多架构与精简模式 | x86_64 原生；aarch64 交叉+QEMU 实测；loongarch64 流程就绪；支持 `-DKYSEARCH_MINIMAL=ON` 无 Qt/RE2/SQLite 编译 |

## 架构

```
┌────────────────── kysearch-gui（Qt5 Widgets，现代 3 栏浮卡） ──────────────────┐
│ 顶栏：Hero 搜索框 │ 路径/Aa/全字/.* │ 分布/预览/主题/⋯ │ 10 分类水平胶囊过滤条 │
│ 左卡：结果分布 │ 中卡：虚拟表格(高亮/图标/拖拽/列排序) │ 右卡：异步代码/图/PDF预览 │
│ 默认自动探测 daemon（--local / --remote / --toggle 单实例 / poll() X11 热键）   │
└──────────────────▲──────────────────────────────────▲──────────────────────────┘
                   │ Unix socket（0600 + SO_PEERCRED）
                   │ SEARCH2(req_id/服务端排序/真实总数/分页) / SEARCH / PING / STATUS / RESCAN / STOP
┌──────────────────┴────────── kysearchd（v0.3.0） ────┴─────────────────────────┐
│ 查询引擎：v5 parent_id 树 + 65536 CSR 2-gram + 拼音归一化 + 通配符/RE2/相关性排序 │
│ 全文索引：SQLite FTS5 trigram（事件驱动，白名单扩展名）                           │
│ 监控三级链：多挂载点 fanotify(L1) → inotify(L2) → 流式增量差异对账(L3)            │
│ 外接存储：/proc/mounts POLLPRI 热插拔监控（可选） │ Linux openat/fstatat 扫描器  │
└────────────────────────────────────────────────────────────────────────────────┘
```

## 快速开始

```bash
# 构建（依赖见 docs/ADAPTATION.md）
sudo apt install -y build-essential cmake pkg-config qtbase5-dev \
                    libre2-dev libsqlite3-dev libdbus-1-dev libx11-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j$(nproc)

# 一分钟体验
./build/kysearch-cli --version                           # 0.3.0
./build/kysearch-cli scan ~/some/dir --progress          # 建索引（v5 快照）
./build/kysearch-cli search 手机                          # 中文子串（按相关性排序）
./build/kysearch-cli search shouji                       # 拼音全拼 / 模糊音归一化
./build/kysearch-cli search "*.docx folder:报告"          # 通配符 + 过滤别名
./build/kysearch-cli search "ext:docx dm:today 报告"      # 过滤器 + AND
./build/kysearch-cli search --regex '^IMG_\d{4}'         # 正则
./build/kysearch-cli search 手机 --csv out.csv            # CSV 导出
./build/kysearch-cli dup --db ~/.cache/kysearch/index.bin # 重复文件查找
./build/kysearchd --config ~/.config/kysearch/kysearchd.conf --dbus
./build/kysearch-gui                                     # 自动探测并连接 kysearchd
```

## 测试矩阵（全部通过）

```bash
cd build && ctest --output-on-failure  # 单元测试：v5树/CSR/拼音归一化/通配符/相关性/快照/大小写路径
tests/integration.sh                   # 3 万文件集成 + find 交叉验证 + 拼音断言
tests/daemon.sh                        # 守护进程端到端：实时增删改名/目录树/全文/对账/退出
tests/rescan-race.sh                   # 增量对账 × 实时变更竞态压测（8 轮风暴零丢失）
tests/dbus.sh                          # D-Bus org.kysearch.Daemon Ping/Search 验证
sudo tests/fanotify-root.sh            # L1 fanotify root 冒烟（文件系统级监控）
packaging/make-deb.sh                  # 生成 kysearch_0.3.0_amd64.deb
packaging/cross-aarch64.sh             # aarch64 交叉编译 + QEMU 实测
```

实测数据（`iworks-devbox` Ubuntu 26.04 x86_64，v0.3.0）：

| 指标 | 实测数值（v0.3.0） | 对比旧版变化 |
|---|---|---|
| 30,509 项混合树扫描（2 线程） | **39–40 ms** | 2.05× 提速（原 80 ms） |
| 30,509 项内存池（`lname`/`name`/`pname`） | **2.9 MB**（0.1 / 0.5 / 1.0 MB） | **-50% 总池 / -63% `pname`** |
| 30,509 项 v5 快照大小 / 加载耗时 | **6.3 MB** / **5.9 ms** | -28% 体积（原 8.8 MB / 7.7 ms） |
| 100,100 项全中文 CJK 树扫描（4 线程） | **185 ms**，峰值 RSS **75.6 MB** | 原 ~688 ms |
| 100,100 项 v5 快照大小 / 加载耗时 | **52.6 MB** / **39.1 ms**（`lname` 0.0 MB、`name` 3.1 MB、`pname` 21.0 MB） | — |
| 100,100 项 `kysearchd` 常驻 & `RESCAN` 峰值 | `VmRSS=80.1 MB`，`VmHWM=80.2 MB` | 消除 2× 对账 RSS 尖峰，远低于 512M 限额 |
| 文件变更 → 可搜 | ≈1s（inotify/fanotify + 200ms 去抖） | 多挂载点 L1 完整支持 |

## 目录结构

```
src/core/     index(v5树/CSR倒排/相关性/通配符/快照) scanner(openat并行扫描)
              monitor(多挂载点fanotify/inotify/流式增量对账) pinyin(归一化拼音键)
              textindex(FTS5全文) fsutil
src/daemon/   kysearchd：SEARCH2/SEARCH IPC + D-Bus + 监控 + 外接存储热插拔 + 内容索引
src/cli/      命令行：scan/search/info/status/stop/dup，支持 --socket / --version
src/gui/      Qt5 界面：mainwindow(现代3栏UI) resultmodel(高亮/图标/拖拽) hotkey(poll X11热键)
tests/        test_core 单元 / gen_tree / integration|daemon|rescan-race|dbus|fanotify-root
packaging/    make-deb.sh 打包 / cross-aarch64.sh 交叉 / desktop / svg / systemd
tools/        gen_pinyin.py 拼音表生成（pypinyin）
docs/         ADAPTATION.md 麒麟适配指南 / OPTIMIZATION_PLAN.md 架构优化执行记录
```

## 设计要点

- **v5 目录树索引（`KYS5`）**：移除完整路径 `opath_arena_`，改由 `parent_id` + `name_arena_` 拼装完整路径，全小写文件名通过 `kFlagLowerSame` 复用免重复存储；采用开放寻址 `PathSlot` 哈希表按 Linux 精确大小写定位路径。
- **65536 定长 CSR 2-gram 倒排**：`gram_off_` 定长 65537 实现 O(1) 直接寻址；`finalize()` 采用两趟计数法 + 栈/定长 `seen[65536]` 去重数组，彻底消除 `unordered_map` 临时聚桶峰值内存。
- **拼音模糊音归一化**：`pinyin_key()` 仅展开多音字并对结果做 `zh→z`、`ch→c`、`sh→s`、`l→n`、`h→f` 归一化；查询侧对纯 ASCII 词同步归一化查倒排，兼顾模糊音召回与超低内存占用。
- **相关性排序与通配符**：正向非正则词默认按 `精确 > 前缀 > 子串 > 拼音全拼 > 首字母` 评分排序；`*`/`?` 走线性时间迭代 glob 匹配并提取最长字面量走 2-gram 加速。
- **流式增量对账与多挂载点 L1**：`run_rescan()` 流式遍历磁盘对比位图增量 `upsert`/`remove`，仅在墓碑超 20% 时压缩；L1 `fanotify` 按 `fsid` 管理多挂载点 `fd` 并在卸载时回收，不阻塞 U 盘安全弹出。
- **热键与 Wayland 兼容**：X11 热键线程以 `poll(ConnectionNumber, stop_pipe)` 零空转等待；Wayland / UKUI 会话下可通过系统快捷键绑定 `kysearch-gui --toggle` 实现全局唤起。

## 许可与声明

拼音数据由 pypinyin 生成（MIT）。其余代码为本项目原创，供麒麟生态使用。

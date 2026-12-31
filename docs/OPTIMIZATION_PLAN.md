# KySearch 优化与重构执行方案（Antigravity 执行文档）

> 本文档基于对 `kysearch` 初版源码的静态审查整理而成，面向 AI 编程助手（Antigravity）分阶段直接执行。
> 每个任务均包含**目标文件、问题描述、具体改动方案与验收标准**。执行时请按 Phase 1 → Phase 2 → Phase 3 顺序推进，每完成一项即运行对应测试并勾选任务清单。

---

## 全局约束与基线要求

1. **兼容基线**：银河麒麟 V10 SP1/SP2/SP3（C++17、Qt5 ≥ 5.9、glibc ≥ 2.31、SQLite ≥ 3.31、X11/Wayland）。
2. **多架构兼容**：保持 `kysearch_core`、`kysearchd`、`kysearch-cli` 不依赖 Qt，确保 `-DKYSEARCH_MINIMAL=ON` 可正常编译。
3. **测试门禁**：每次修改后必须通过：
   ```bash
   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j$(nproc)
   cd build && ctest --output-on-failure
   ```
   涉及守护进程、监控或竞态的改动，需额外运行 `tests/integration.sh`、`tests/daemon.sh`、`tests/rescan-race.sh`。

---

## Phase 1：P0 缺陷修复与远程协议稳固（优先执行）

### 任务清单
- [x] P1-1 修复 `TextIndex` 扩展名大小写转换无效 Bug
- [x] P1-2 修复 `Monitor::add_subtree` 丢失 `mtime` 问题
- [x] P1-3 修复 D-Bus `Search` 并发无锁读取悬垂引用风险
- [x] P1-4 修复 Linux 路径唯一键大小写敏感语义
- [x] P1-5 修复多挂载点场景下 L1 `fanotify` 单 `mount_fd_` 失效问题
- [x] P1-6 重构远程 IPC 协议（`req_id`、服务端排序、真实总数、保活防 30s 断连）
- [x] P1-7 GUI 默认自动探测连接守护进程（修复桌面入口/自启落入本地快照模式）

---

### P1-1：修复 `TextIndex` 扩展名大小写转换无效 Bug
- **目标文件**：`src/core/textindex.cpp`（约第 16–26 行 `has_ext`）
- **问题描述**：`for (char c : ext)` 为值拷贝而非引用，大小写转换未写回 `ext`，导致 `.TXT`、`.MD`、`.LOG` 等大写扩展名文件被 `TextIndex::want_file()` 错误跳过。
- **改动方案**：
  - 将 `for (char c : ext)` 改为 `for (char& c : ext)`。
  - 在 `tests/test_core.cpp` 中补充大写扩展名（如 `README.MD`、`NOTE.TXT`）的 `want_file()` 单元测试。
- **验收标准**：`TextIndex::want_file("/tmp/A.TXT", 1024, 100)` 返回 `true`，`ctest` 通过。

---

### P1-2：修复 `Monitor::add_subtree` 丢失 `mtime` 问题
- **目标文件**：`src/core/monitor.cpp`（约第 286–315 行 `Monitor::add_subtree`）
- **问题描述**：新目录整树搬入或复制进来时，`idx_.upsert(..., 0, ...)` 将 `mtime` 硬编码为 `0`（1970-01-01），导致 `dm:today` 过滤器与按修改时间排序失效。
- **改动方案**：
  - 在 `add_subtree()` 中对目录和常规文件通过 `::lstat(p.c_str(), &st)` 获取真实的 `(std::int64_t)st.st_mtime`（以及文件的 `(u64)st.st_size`），传入 `idx_.upsert()`。
  - 若 `lstat` 失败（如竞态被删），跳过该条。
- **验收标准**：在监控目录下 `cp -r` 或 `mv` 一个包含文件的目录后，查询结果的 `mtime` 为真实时间且可被 `dm:today` 命中。

---

### P1-3：修复 D-Bus `Search` 并发无锁读取悬垂引用风险
- **目标文件**：`src/daemon/main.cpp`（约第 253–258 行 `dbus_handle`）
- **问题描述**：`dbus_handle` 直接调用 `g_dbus_idx->opath(res[i])` 未持共享锁，与后台 `upsert`/对账 `swap` 并发时存在悬垂指针与 UAF 崩溃风险。
- **改动方案**：
  - 改用 `g_dbus_idx->snapshot_row(res[i], sz, mt, ty, path)` 获取安全拷贝的 `path`（与 Unix socket 路径保持一致）。
  - 同时校验 `res[i]` 越界保护（可在 `FileIndex::snapshot_row` 内部增加 `if (i >= entries_.size()) return false;` 返回值）。
- **验收标准**：编译通过且 D-Bus 压测与 `RESCAN` 并发无崩溃；`tests/dbus.sh` 通过。

---

### P1-4：修复 Linux 路径唯一键大小写敏感语义
- **目标文件**：`src/core/index.h`、`src/core/index.cpp`（`hash_ci`、`by_lpath_`、`find_by_path`、`remove_by_path`、`upsert`、`relock_link_parent`、`remove_by_path_prefix`）
- **问题描述**：Linux 文件系统区分大小写，同目录下 `Readme.md` 和 `README.md` 可同时存在。当前用 `hash_ci` + `path_eq_ci` 作为唯一键，`upsert("README.md")` 会把 `Readme.md` 误标记为 `dead_`。
- **改动方案**：
  - 将 `by_lpath_` 语义改为精确路径哈希 `by_path_`（使用区分大小写的 FNV-1a 64 位哈希 `hash_exact(std::string_view)`，精确比较 `opath(idx) == path`）。
  - `find_by_path`、`remove_by_path`、`upsert`、`relock_link_parent`、`remove_by_path_prefix` 全部按原始大小写精确匹配路径。
  - 搜索查询（`term_match`、`pass_filters` 的 `path:` 子串过滤等）保持原有默认大小写不敏感行为不变。
- **验收标准**：在 `tests/test_core.cpp` 中新增同目录 `Readme.md` 与 `README.md` 共存的 `upsert`/`remove_by_path` 用例，两者互不覆盖且均可搜到。

---

### P1-5：修复多挂载点场景下 L1 `fanotify` 单 `mount_fd_` 失效问题
- **目标文件**：`src/core/monitor.h`、`src/core/monitor.cpp`（`setup_fanotify`、`drain_fanotify`、`stop`）
- **问题描述**：`setup_fanotify()` 仅打开了 `opt_.roots[0]` 的 `mount_fd_`。当配置多个不同分区的根目录（如 `/home` 和 `/mnt/data`）时，`open_by_handle_at(mount_fd_, fh, ...)` 对非 `roots[0]` 分区的事件会返回失败。
- **改动方案**：
  - 将 `int mount_fd_ = -1;` 替换为按 `fsid` 索引的映射（如 `std::unordered_map<uint64_t, int> fsid2mountfd_`，key 为 `__kernel_fsid_t` 的 `val[0]/val[1]` 拼接，或按 `roots` 遍历 `statfs` 取 `f_fsid` 打开各挂载点 `fd`）。
  - `setup_fanotify()` 对每个 `root` 获取 `f_fsid`，去重后打开 `O_RDONLY | O_DIRECTORY | O_CLOEXEC` 并做 `open_by_handle_at` 探测。
  - `drain_fanotify()` 中根据 `fid->fsid` 从 `fsid2mountfd_` 查找对应的 `mount_fd`（找不到时回退尝试所有已打开 `mount_fd`）。
  - `stop()` 中统一关闭所有 `fd` 并清空映射。
- **验收标准**：`sudo tests/fanotify-root.sh` 通过；跨挂载点多根配置下两个分区的创建/删除事件均能被 L1 捕获。

---

### P1-6：重构远程 IPC 协议（`req_id`、服务端排序、真实总数、防空闲断连）
- **目标文件**：`src/daemon/main.cpp`、`src/cli/main.cpp`、`src/gui/mainwindow.h`、`src/gui/mainwindow.cpp`、`src/gui/resultmodel.h`、`src/gui/resultmodel.cpp`
- **问题描述**：
  1. GUI 硬编码 `limit=5000` 并忽略服务端 `OK <total>`，客户端只在 5000 条里做“假排序”。
  2. 服务端设了 30s `SO_RCVTIMEO`，导致 GUI 空闲 30s 被动断连、状态栏反复闪烁重连。
  3. 协议无 `req_id`，连续快速输入时旧响应可能与新响应串包。
- **改动方案**：
  1. **协议向后兼容升级**：
     - 新增 `SEARCH2\t<req_id>\t<flags>\t<sort_col>\t<sort_dir>\t<offset>\t<limit>\t<raw>\n`（保留旧 `SEARCH` 命令兼容已有 CLI/测试脚本）。
     - 响应格式：`OK <req_id> <total>\n` → 若干行 `(F|D)\t<size>\t<mtime>\t<path>\n` → `END <req_id>\n`。
     - `sort_col` 支持 `name|path|size|mtime|type`，`sort_dir` 支持 `asc|desc`。
  2. **服务端排序**：
     - 在 `FileIndex` 中提供按 `(sort_col, sort_dir)` 排序的接口（当 `sort_col == name && asc && order_valid_` 时直接复用 `rank_` 整数排序）。
     - `daemon` 端对全量命中排序后再按 `[offset, offset + limit)` 切片返回，并汇报真实 `total`。
  3. **长连接保活与超时修复**：
     - `daemon` 客户端读循环改用 `poll(fd, 500ms)` 检查 `g_stop`（而非粗暴的 30s `SO_RCVTIMEO` 断开正常长连接）；可设置较长空闲超时（如 10 分钟）并由 GUI 每 60s 发一次 `PING` 保活。
  4. **GUI 接入**：
     - `MainWindow` 维护递增 `remoteReqId_`，收到非当前 `req_id` 的响应行直接丢弃。
     - 状态栏正确展示真实总数（如 `命中 128,450（显示前 5000）· 12 ms`），表头点击排序时向服务端重发 `SEARCH2` 获取全局正确排序结果。
     - 支持滚动到底部或按页加载更多（或虚拟窗口分页缓存）。
- **验收标准**：
  - `tests/daemon.sh` 保持通过（兼容旧 `SEARCH`）。
  - GUI 远程模式下静置 2 分钟不断连；超过 5000 条结果时点击“大小”降序能正确展示全局最大文件；快速连续输入不串包。

---

### P1-7：GUI 默认自动探测守护进程
- **目标文件**：`src/gui/main.cpp`、`src/gui/mainwindow.cpp`、`packaging/kysearch.desktop`
- **问题描述**：`kysearch.desktop` 与开机自启写死 `Exec=kysearch-gui`（未带 `--remote`），导致普通用户从菜单启动时默认走本地快照模式，与 `kysearchd` 实时服务割裂。
- **改动方案**：
  - 新增 `--local` 参数强制本地快照模式；默认无参数启动时，自动探测 `kysearchd` socket（尝试短超时连接）：
    - 若守护进程在线，自动以实时远程模式运行；
    - 若守护进程未运行，自动降级为本地快照模式，并在状态栏给出温和提示（或在设置/托盘提供一键启动 `systemctl --user start kysearch`）。
  - 保留 `--remote` 参数（强制远程模式 + 断线自动重连）。
- **验收标准**：启动 `kysearchd` 后直接运行 `kysearch-gui`（不带参数）自动进入守护进程实时模式；停止 `kysearchd` 后直接运行 `kysearch-gui` 自动回退本地模式正常工作。

---

## Phase 2：P1 内存与性能架构升级（百万级文件稳定运行）

### 任务清单
- [x] P2-1 索引数据结构升级 v5：`parent_id` 目录树替代全路径 Arena
- [x] P2-2 扁平倒排升级：65536 定长偏移表 + 两趟计数法（CSR）消除 `finalize()` 峰值内存
- [x] P2-3 拼音索引瘦身：模糊音归一化（索引期+查询期同步归一化）
- [x] P2-4 L3 对账改流式差异比对（消除双倍内存峰值与 512M OOM 隐患）
- [x] P2-5 扫描器改用 `openat` + `readdir` + `fstatat` 提速 2–3 倍

---

### P2-1：索引数据结构升级 v5（`parent_id` 目录树）
- **目标文件**：`src/core/index.h`、`src/core/index.cpp`
- **问题描述**：`opath_arena_` 为每条记录存储完整绝对路径，百万文件仅路径串+`unordered_multimap` 就占 150–250MB。
- **改动方案**：
  - `Entry` 布局升级（快照版本升至 `KYS5` / `version = 5`）：
    - 移除 `opath_off/opath_len`，改为 `u32 parent_id`（根目录为 `kNone`）+ `u32 name_off, name_len`（原始大小写文件名，存入 `name_arena_`）。
    - 若文件名全小写（常见），可复用 `name_arena_` 偏移而无需在 `lname_arena_` 重复存一份（通过标志位 `flags` 标记，进一步省内存）。
  - 提供 `std::string build_path(u32 i) const`（沿 `parent_id` 向上回溯拼装完整路径，仅在返回结果行、路径模式校验和 `snapshot_row` 时调用）。
  - `by_path_` 改为 `(parent_id, name_hash)` 紧凑索引或开放寻址哈希表，取代高开销的 `std::unordered_multimap<u64, u32>`。
  - 兼容旧快照：加载 `version < 5` 时返回 `false` 触发自动重建并提示日志。
- **验收标准**：100 万条目合成树常驻 RSS 内存降至 ≤ 180MB；全套 `test_core` 单元测试与 `integration.sh` 通过。

---

### P2-2：扁平倒排优化（65536 定长偏移表 + 两趟 CSR 构建）
- **目标文件**：`src/core/index.h`、`src/core/index.cpp`（`finalize`、`gram_find`、快照读写）
- **问题描述**：
  1. `finalize()` 用 `std::unordered_map<u32, std::vector<u32>> buckets` 临时聚桶，百万文件时瞬时内存暴涨且碎片严重。
  2. `gram_find()` 对 `gram_keys_` 做 `std::lower_bound` 二分，而 2-gram key 本身仅 16 位（0..65535）。
- **改动方案**：
  - 用定长 `std::vector<u64> gram_off_(65537, 0)` 替代 `gram_keys_` + `gram_off_`（仅占 512KB，查询变为 `O(1)` 数组直接寻址）。
  - `finalize()` 改用两趟 CSR 构建：
    - Pass 1：遍历存活条目，对每条内部去重（用轻量小数组或 `last_entry[65536]` 标记数组 `u32 seen[65536]` 判断该 gram 是否已计入当前 entry `i`，零堆分配！），累加 `counts[key]++`。
    - 前缀和生成 `gram_off_[0..65536]`，一次性精确 `gram_data_.resize(total)`。
    - Pass 2：再次遍历存活条目，同样用 `seen[65536]` 去重，直接写入 `gram_data_[cursor[key]++] = i`。
- **验收标准**：`finalize()` 期间不再创建 `unordered_map buckets`，峰值额外内存 < 1MB，10 万条 `finalize()` 耗时降低 40% 以上。

---

### P2-3：拼音索引归一化瘦身
- **目标文件**：`src/core/pinyin.h`、`src/core/pinyin.cpp`、`src/core/index.cpp`
- **问题描述**：当前 `pinyin_key()` 在索引期把 5 对模糊音做笛卡尔积展开（`cap=16`），导致 `pname_arena_` 和倒排膨胀，且长中文名易触及上限截断后续汉字。
- **改动方案**：
  - 新增归一化函数 `std::string pinyin_normalize(std::string_view s)`：将模糊音统一折算为规范形式（`zh→z`、`ch→c`、`sh→s`、`l→n`、`h→f`，仅作用于声母/拼音键）。
  - `pinyin_key()` 仅展开**多音字**（上限可缩至 4–8），并对结果统一执行 `pinyin_normalize()`，不再在索引期展开模糊音变体。
  - 在 `FileIndex::term_candidates()` 与 `term_match()` 中，对纯 ASCII 小写查询词额外计算其归一化形式去匹配 `pname` 与 2-gram 倒排。
- **验收标准**：原有模糊音测试用例（`z/zh`、`c/ch`、`s/sh`、`n/l`、`f/h`）全部通过；10 万全中文名树的 `pname_bytes` 与 `gram_postings` 下降 ≥ 50%。

---

### P2-4：L3 对账内存优化（防 `MemoryMax=512M` OOM）
- **目标文件**：`src/core/monitor.cpp`（`run_rescan`）
- **问题描述**：`run_rescan()` 在内存中同时持有旧 `idx_` 与新 `fresh`，容易触碰 `kysearch.service` 的 `MemoryMax=512M` 限制。
- **改动方案**：
  - 方案 A（推荐，增量对账）：对账线程扫描目录树时，先采集轻量 `(path, size, mtime, type)` 或逐目录与现有 `FileIndex` 比对，仅对新增/修改/消失的路径调用 `upsert`/`remove_by_path`；仅当墓碑比例（`dead / total > 20%`）过高时才做一次紧凑压缩。
  - 方案 B（保底）：若保留全量 `swap`，需在 `swap` 前释放 `fresh` 中非必要临时缓冲，并配合 P2-1/P2-2 将单份索引控制在 150MB 以内。
- **验收标准**：在 `tests/rescan-race.sh` 压测中零丢失且进程峰值 RSS 相比之前下降 40%+。

---

### P2-5：扫描器底层系统调用提速
- **目标文件**：`src/core/scanner.cpp`
- **问题描述**：`std::filesystem::directory_iterator` 在循环内多次调用 `is_symlink`/`is_directory`/`is_regular_file`/`file_size`/`last_write_time`，造成冗余 `stat` 系统调用及 `file_clock` 偏移换算。
- **改动方案**：
  - Linux 平台（`#ifdef __linux__`）改用 `openat` + `fdopendir` + `readdir`：
    - 优先读取 `ent->d_type` 跳过 `DT_LNK`、`.`、`..`；
    - 仅在 `d_type == DT_UNKNOWN` 或需要获取 `size`/`mtime` 时调用单次 `fstatat(dirfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW)`；
    - 直接读取 `st.st_size` 和 `st.st_mtim.tv_sec`。
- **验收标准**：10 万文件扫描耗时明显下降，结果与 `find` 交叉验证（`tests/integration.sh`）100% 一致。

---

## Phase 3：P2 Everything 级体验与麒麟生态打磨

### 任务清单
- [x] P3-1 搜索结果匹配关键词高亮（`QStyledItemDelegate`）
- [x] P3-2 相关性默认排序（精确 > 前缀 > 子串 > 拼音全拼 > 首字母）
- [x] P3-3 通配符语法支持（`*`、`?`）与常用过滤别名（`file:`/`folder:`）
- [x] P3-4 文件图标展示（带缓存）与结果列表拖拽导出（`text/uri-list`）
- [x] P3-5 预览面板异步化 + 代码后缀补全 + PDF 首页预览
- [x] P3-6 X11 热键改 `poll` 零空转 + 单实例 `--toggle`（Wayland/UKUI 适配）
- [x] P3-7 外接存储（U 盘/移动硬盘）挂载感知
- [x] P3-8 版本号统一与 `deb` 打包依赖规范化

---

### P3-1：结果列表匹配关键词高亮
- **目标文件**：`src/gui/resultmodel.h`、`src/gui/resultmodel.cpp`、`src/gui/mainwindow.cpp`（新增轻量 `HighlightDelegate`）
- **改动方案**：为 `QTableView` 的名称列（路径模式下含路径列）注册自定义 `QStyledItemDelegate`，根据当前正向搜索词对命中子串进行加粗/主题高亮绘制。

### P3-2：相关性排序模式
- **目标文件**：`src/core/index.h`、`src/core/index.cpp`
- **改动方案**：在“按名称”或新增“相关性”排序下，对命中项计算轻量分数：`精确文件名(100) > 前缀匹配(80) > 文件名子串(60) > 拼音全拼(40) > 拼音首字母(20)`，同分再按 `rank_` 排序，避免常用精确匹配被海量无关包含项淹没。

### P3-3：通配符与常用别名
- **目标文件**：`src/core/index.cpp`（`parse_query`、`term_match`、`term_candidates`）
- **改动方案**：
  - 当非正则模式下的词条包含 `*` 或 `?` 时，按通配符语义匹配（抽取最长非通配子串走 2-gram 倒排加速，再做线性时间 glob 匹配）。
  - 支持 `folder:` / `dir:` 等价 `type:dir`，`file:` 等价 `type:file`。

### P3-4：文件图标与拖拽支持
- **目标文件**：`src/gui/resultmodel.h`、`src/gui/resultmodel.cpp`、`src/gui/mainwindow.cpp`
- **改动方案**：
  - 在 `ResultModel::data()` 的 `Qt::DecorationRole` 中，按文件扩展名/目录类型缓存 `QFileIconProvider` 图标（按扩展名缓存，避免每行触发磁盘 I/O）。
  - 开启 `view_->setDragEnabled(true)`，在 `ResultModel` 中实现 `flags()`（加 `Qt::ItemIsDragEnabled`）、`mimeTypes()` 和 `mimeData()`（返回 `QUrl::fromLocalFile` 列表），支持直接拖入 WPS、微信、麒麟 Peony 文件管理器。

### P3-5：预览面板异步化与格式扩展
- **目标文件**：`src/gui/mainwindow.h`、`src/gui/mainwindow.cpp`
- **改动方案**：
  - 将 `updatePreview()` 中的文件读取和 `QPixmap::scaled` 移至后台线程（带递增 `previewGen_` 取消过期任务），防止大图片或慢盘卡死 UI。
  - 扩充纯文本预览扩展名白名单：增加 `.py/.java/.go/.rs/.js/.ts/.sh/.cmake/.sql/.vue/.css/.toml/.gradle/.properties`。
  - 若系统存在 `pdftoppm`（poppler-utils），对 `.pdf` 文件异步渲染第 1 页缩略图展示。

### P3-6：热键零空转与 Wayland 兼容
- **目标文件**：`src/gui/hotkey.cpp`、`src/gui/main.cpp`、`src/gui/mainwindow.cpp`
- **改动方案**：
  - `GlobalHotkey::run()` 中用 `poll()` 同时监听 `ConnectionNumber(d)` 与 `stop_pipe_[0]`，彻底移除 `usleep(100000)` 轮询。
  - GUI 启动时监听本地单实例 socket（如 `$XDG_RUNTIME_DIR/kysearch-gui.sock`），新增命令行参数 `kysearch-gui --toggle`：若已有实例运行，发 `TOGGLE` 指令唤起/隐藏主窗口并立即退出。Wayland/UKUI 用户可在「系统设置→快捷键」中绑定 `kysearch-gui --toggle` 实现全局唤起。

### P3-7：外接存储热插拔感知
- **目标文件**：`src/daemon/main.cpp`、`src/core/monitor.h`、`src/core/monitor.cpp`
- **改动方案**：
  - 可选配置项 `auto-index-removable=true/false`（默认关闭，用户可在设置页开启）。
  - 监听 `/proc/mounts`（`poll` 监听 `POLLPRI | POLLERR`），检测到 `/media/$USER/*` 或 `/run/media/$USER/*` 新挂载时自动加入增量扫描与监控，卸载时调用 `remove_by_path_prefix()` 清理索引。

### P3-8：版本统一与 deb 打包规范化
- **目标文件**：`CMakeLists.txt`、`packaging/make-deb.sh`、`src/gui/main.cpp`、`src/cli/main.cpp`
- **改动方案**：
  - 统一 `CMakeLists.txt` 的 `project(kysearch VERSION 0.3.0)`，并通过 `KYSEARCH_VERSION_STR` 宏统一注入 `kysearch-cli`、`kysearch-gui`、`kysearchd`。
  - `packaging/make-deb.sh` 自动从 `CMakeLists.txt` 提取版本号；`amd64` 依赖补齐 `libqt5dbus5 (>= 5.9), libx11-6`；替换 `Maintainer` 与 `Homepage` 中的 `example.invalid` 占位符。

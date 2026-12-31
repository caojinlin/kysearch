# 麒麟（银河麒麟 V10 / UKUI）适配与上架指南

## 1. 依赖矩阵

| 依赖 | 版本要求 | V10 SP1/SP2/SP3 | 说明 |
|---|---|---|---|
| g++ / clang | C++17 | ✅ 自带 | 核心引擎纯标准库（无 Qt 依赖） |
| Qt5 Widgets / Network / DBus | **≥ 5.12** | ✅（UKUI 同源 Qt5） | 仅 GUI 需要（`libqt5widgets5`、`libqt5network5`、`libqt5dbus5`） |
| libre2 | ≥ 9 | ⚠️ 需安装 | 正则搜索（缺失则自动禁用，不挡编译） |
| libsqlite3（FTS5） | ≥ 3.31 | ⚠️ 需安装 | 全文内容搜索（缺失则自动禁用） |
| libdbus-1 | 任意 | ✅ | 守护进程 `--dbus` 接口（`org.kysearch.Daemon`） |
| libx11 | 任意 | ✅ | X11 全局热键 `Ctrl+Alt+K`（缺失自动禁用） |
| poppler-utils（`pdftoppm`） | 可选 | ⚠️ 可选安装 | 预览面板 `.pdf` 首页缩略图渲染（缺失时自动回退元信息展示） |

安装构建依赖（麒麟 / Ubuntu 同源 apt）：

```bash
sudo apt install -y build-essential cmake pkg-config qtbase5-dev \
                    libre2-dev libsqlite3-dev libdbus-1-dev libx11-dev
# 可选：启用 PDF 首页预览
sudo apt install -y poppler-utils
```

## 2. 构建与安装

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
sudo dpkg -i kysearch_0.3.0_amd64.deb && sudo apt-get install -f -y  # 或 ./packaging/make-deb.sh 自行打包
systemctl --user enable --now kysearch                               # 启用守护进程（实时索引）
kysearch-gui                                                         # 默认自动探测守护进程
```

启动模式说明：
- **默认无参数（`kysearch-gui`）**：启动时以 200ms 短超时探测 `kysearchd` socket，在线则自动进入实时索引模式，未运行则平滑降级为本地快照模式；
- **强制远程（`kysearch-gui --remote`）**：始终连接守护进程并在断线后自动重连；
- **强制本地（`kysearch-gui --local`）**：不探测守护进程，直接使用本地快照（`~/.cache/kysearch/index.bin`）；
- **单实例切换（`kysearch-gui --toggle`）**：若已有 GUI 实例运行，通过 `$XDG_RUNTIME_DIR/kysearch-gui.sock` 唤起/隐藏主窗口并立即退出，适用于 Wayland / UKUI 全局快捷键绑定。

## 3. 监控级别与权限（三级降级链）

守护进程启动时自动探测，逐级降级，`kysearch-cli status` 可查当前级别：

| 级别 | 机制 | 权限要求 | 麒麟场景 |
|---|---|---|---|
| L1 fanotify | 文件系统级标记 + 多挂载点 `fsid` 句柄解析 | root（`CAP_DAC_READ_SEARCH`） | 以系统服务部署时可用，支持多分区/多挂载点实时监控 |
| L2 inotify | 目录级 watch | 普通用户 | 用户服务的默认级别 |
| L3 流式增量对账 | 低频流式扫描差异比对（仅在墓碑 >20% 时压缩） | 普通用户 | 永远兜底运行，消除双倍内存尖峰，修复事件漂移 |

- 用户服务（推荐）：L2+L3，零配置。
- 想要 L1：将 unit 安装为系统服务（`/etc/systemd/system`，`User=root`），
  或直接 `sudo kysearchd --level fanotify ...`。仓库 smoke 测试：
  `sudo tests/fanotify-root.sh`。
- inotify watch 上限不足时守护进程会记录告警并依赖对账补齐；建议：
  `echo fs.inotify.max_user_watches=1048576 | sudo tee -a /etc/sysctl.conf`
- 外接存储（U 盘/移动硬盘）热插拔感知：默认关闭，可在 GUI 设置页勾选「自动索引外接存储」或配置 `auto-index-removable=true`（监听 `/proc/mounts` 自动挂载索引并在弹出时回收监听句柄，不阻塞卸载）。

## 4. 多架构（飞腾/鲲鹏/龙芯）

| 架构 | 方案 | 状态 |
|---|---|---|
| x86_64（兆芯/海光/Intel） | 本机构建 | ✅ 已验证 |
| aarch64（飞腾/鲲鹏） | `packaging/cross-aarch64.sh` 交叉编译 + QEMU 实测 | ✅ 已验证 |
| loongarch64（龙芯） | 需麒麟软件源或 loongnix 交叉工具链（`loongarch64-linux-gnu-g++`），流程同 aarch64 脚本；GUI 需目标架构 Qt5 | 📄 流程就绪 |

核心引擎与 CLI/守护进程不依赖 Qt，可用 `-DKYSEARCH_MINIMAL=ON -static`
静态编译后直接部署；GUI 在目标机上原生构建即可（同一套 CMake）。

## 5. UKUI 桌面集成

- **桌面入口与自动连接**：deb 安装后出现在开始菜单「系统工具」（`Exec=kysearch-gui`），自动探测并连接已启动的 `kysearchd` 实时服务；
- **现代 3 栏浮卡布局**：顶栏集成圆角搜索框、模式胶囊（路径/Aa/全字/.*）、右功能区（分布/预览/亮暗切换/更多菜单）以及水平 10 分类过滤胶囊条（全部/文件夹/文档/表格/演示/PDF/图片/视频/音频/压缩文件，含 WPS 扩展名 `wps`/`et`/`dps`）；
- **高亮、图标、拖拽与异步预览**：
  - 搜索结果支持主题感知的关键词高亮（`HighlightDelegate`）与按扩展名缓存的文件图标；
  - 支持直接从结果列表拖拽文件（`text/uri-list`）到 WPS、微信、麒麟 Peony 文件管理器；
  - 右侧预览浮卡包含文件头卡（大图标/大小/修改时间/打开/所在文件夹/复制路径按钮）与后台异步渲染区，支持纯文本、主流代码后缀、图片以及（安装 `pdftoppm` 时的）PDF 首页缩略图；
- **主题与自启**：顶栏按钮、更多菜单与托盘菜单均支持跟随系统 / 浅色 / 深色主题；设置页支持多根目录管理、外接存储自动索引开关及开机自启配置；保存后 systemd 用户服务自动重启生效、GUI 自动重连；
- **文件管理器定位**：右键或预览区「所在文件夹」走 freedesktop `FileManager1.ShowItems`（麒麟 Peony 原生支持），直接打开并高亮选中该文件；
- **X11 与 Wayland 全局唤起**：
  - X11 会话下内置零空转 `poll()` 监听的 `Ctrl+Alt+K` 全局热键；
  - Wayland / UKUI 会话下可在「系统设置 → 快捷键」中新增自定义快捷键，命令填写 `kysearch-gui --toggle` 即可全局唤起/隐藏。

## 6. 麒麟软件商店上架材料清单

1. deb 包（多架构，`kysearch_0.3.0_<arch>.deb`）+ 签名；
2. 软件截图（620×400 以上 ×4，亮/暗主题）与应用描述；
3. 软件著作权信息、开发商资质；
4. 适配测试报告：麒麟版本（V10 SP1/SP2/SP3）× CPU（x86_64/飞腾/鲲鹏/龙芯）
   矩阵的安装-启动-核心功能记录（可直接引用本仓库 `tests/` 输出）；
5. 联系人与售后支持方式。
审核要点：不要求 root（默认用户态运行）、无危险权限、明示索引范围与
内容搜索 / 外接存储开关（默认均关闭）。

## 7. 安全说明

- 守护进程以普通用户运行，只索引该用户可读文件；打开文件时二次校验；
- 索引与快照存放于 `~/.cache/kysearch/`，卸载即删；
- 全文内容索引与外接存储自动索引默认均关闭，内容索引仅处理白名单纯文本扩展名且单文件 ≤2MB；
- IPC Unix socket（`$XDG_RUNTIME_DIR/kysearch.sock`）文件权限为 **`0600`**，且服务端通过 **`SO_PEERCRED`** 校验对端 UID（仅允许同用户或 root 连接），防止同机其他用户探测路径信息。

## 8. 故障排查

| 现象 | 处理 |
|---|---|
| 搜不到刚建的文件 | `kysearch-cli status` 看级别；L3 模式等待对账周期或执行 `RESCAN` |
| fanotify 不生效 | 需要 root / `CAP_DAC_READ_SEARCH`；普通用户自动降级 inotify 属预期 |
| 旧版快照未加载或中文无结果 | v0.3.0 升级至 `KYS5` 快照格式，旧版快照会自动触发一次重建；也可通过右上角 `⋯` 菜单手动「重建索引」 |
| Wayland 下 `Ctrl+Alt+K` 无效 | 在「系统设置 → 快捷键」中绑定自定义命令 `kysearch-gui --toggle` |
| 内存偏高 | v0.3.0 下 10 万中文文件常驻约 80 MB；超大规模目录可在设置页缩小索引根目录或添加排除目录 |

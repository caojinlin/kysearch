#include "gui/mainwindow.h"

#include <QActionGroup>
#include <QApplication>
#include <QButtonGroup>
#include <QClipboard>
#include <QCloseEvent>
#include <QCompleter>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPalette>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QSplitter>
#include <QStandardPaths>
#include <QProcess>
#include <functional>
#include <algorithm>
#include <cstdio>
#include <QStatusBar>
#include <QStringListModel>
#include <QSystemTrayIcon>
#include <QTableView>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QLocalSocket>
#ifdef KYSEARCH_HAVE_QTDBUS
#include <QDBusInterface>
#include <QDBusReply>
#endif
#include <QListWidget>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QStackedWidget>
#include <QFileDialog>
#include <QFormLayout>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QTextEdit>

#include "core/fsutil.h"
#include "core/pinyin.h"
#include "core/scanner.h"
#ifdef KYSEARCH_HAVE_SQLITE
#include "core/textindex.h"
#endif
#include "gui/hotkey.h"
#include "gui/resultmodel.h"

namespace {
QString human_size_q(qint64 b) {
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  int u = 0;
  double v = (double)b;
  while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
  return u == 0 ? QString("%1 B").arg(b) : QString("%1 %2").arg(v, 0, 'f', 1).arg(units[u]);
}

QIcon makeSearchIcon(const QColor& col) {
  QPixmap pm(18, 18);
  pm.fill(Qt::transparent);
  QPainter p(&pm);
  p.setRenderHint(QPainter::Antialiasing, true);
  QPen pen(col, 1.8, Qt::SolidLine, Qt::RoundCap);
  p.setPen(pen);
  p.drawEllipse(QRectF(2.5, 2.5, 9.5, 9.5));
  p.drawLine(QPointF(10.8, 10.8), QPointF(15.2, 15.2));
  return QIcon(pm);
}

// ---- 开机自启（托盘与设置页共用同一 desktop 文件）----
QString gui_autostart_file() {
  return QDir::homePath() + QStringLiteral("/.config/autostart/kysearch-gui.desktop");
}
void set_gui_autostart(bool on) {
  if (on) {
    QDir().mkpath(QFileInfo(gui_autostart_file()).absolutePath());
    QFile af(gui_autostart_file());
    if (af.open(QIODevice::WriteOnly | QIODevice::Text))
      af.write("[Desktop Entry]\nType=Application\nName=麒麟快搜\n"
               "Exec=kysearch-gui\nTerminal=false\nX-GNOME-Autostart-enabled=true\n");
  } else {
    QFile::remove(gui_autostart_file());
  }
}
// systemctl --user（守护进程以用户服务方式安装时可用）
bool daemon_autostart_enabled() {
  QProcess p;
  p.start(QStringLiteral("systemctl"),
          {QStringLiteral("--user"), QStringLiteral("is-enabled"),
           QStringLiteral("kysearch")});
  if (!p.waitForFinished(3000)) { p.kill(); return false; }
  return p.exitCode() == 0;
}
int set_daemon_autostart(bool on) {
  QProcess p;
  p.start(QStringLiteral("systemctl"),
          {QStringLiteral("--user"),
           on ? QStringLiteral("enable") : QStringLiteral("disable"),
           QStringLiteral("kysearch")});
  if (!p.waitForFinished(5000)) { p.kill(); return -1; }
  return p.exitCode();
}
}  // namespace

MainWindow::MainWindow(const Options& opt, QWidget* parent)
    : QMainWindow(parent), opt_(opt) {
  defaultPalette_ = QApplication::palette();
  buildUi();
  applyTheme(opt_.theme);
  setupTray();
  setupHotkey();
  startPreviewWorker();
  if (opt_.remote) {
    initRemoteConnection();
  } else {
    tryLoadDbOrScan();
    if (opt_.autoDetectDaemon) {
      daemonProbeTimer_ = new QTimer(this);
      daemonProbeTimer_->setInterval(5000);
      connect(daemonProbeTimer_, &QTimer::timeout, this, [this] {
        if (shuttingDown_ || opt_.remote) return;
        QLocalSocket probe;
        probe.connectToServer(opt_.socket);
        if (!probe.waitForConnected(150)) return;
        probe.disconnectFromServer();
        // 守护进程已上线：无感从本地快照模式升级为守护进程实时模式
        daemonProbeTimer_->stop();
        ++searchGen_;
        scanCancel_ = true;
        if (searchThread_.joinable()) searchThread_.join();
        if (scanThread_.joinable()) scanThread_.join();
        index_.clear();
        opt_.remote = true;
        searchEdit_->setEnabled(true);
        initRemoteConnection();
      });
      daemonProbeTimer_->start();
    }
  }
}

void MainWindow::initRemoteConnection() {
  if (sock_) return;
  sock_ = new QLocalSocket(this);
  connect(sock_, &QLocalSocket::connected, this,
          &MainWindow::onRemoteConnected);
  connect(sock_, &QLocalSocket::readyRead, this,
          &MainWindow::onRemoteReadyRead);
  connect(sock_, &QLocalSocket::disconnected, this,
          &MainWindow::onRemoteDisconnected);
  // 断线自动重连（守护进程重启/升级期间无感恢复，如设置保存后的自动重启）
  reconnectTimer_ = new QTimer(this);
  reconnectTimer_->setInterval(3000);
  connect(reconnectTimer_, &QTimer::timeout, this, [this] {
    if (shuttingDown_) return;
    if (sock_->state() == QLocalSocket::ConnectedState) {
      reconnectTimer_->stop();
      return;
    }
    leftStatus_->setText(tr("⟳ 重连守护进程…"));
    sock_->abort();
    sock_->connectToServer(opt_.socket);
  });
  // 长连接 60s 保活 PING（防守护进程空闲超时断开）
  pingTimer_ = new QTimer(this);
  pingTimer_->setInterval(60000);
  connect(pingTimer_, &QTimer::timeout, this, [this] {
    if (shuttingDown_) return;
    if (sock_ && sock_->state() == QLocalSocket::ConnectedState)
      sock_->write("PING\n");
  });
  leftStatus_->setText(tr("⟳ 连接守护进程 %1 …").arg(opt_.socket));
  sock_->connectToServer(opt_.socket);
  reconnectTimer_->start();  // 首连失败也由该定时器兜底重试
}

void MainWindow::showAndFocus() {
  show();
  raise();
  activateWindow();
  searchEdit_->setFocus();
  searchEdit_->selectAll();
}

void MainWindow::requestForceQuit() {
  forceQuit_ = true;
  close();
  qApp->quit();
}

MainWindow::~MainWindow() {
  shuttingDown_ = true;
  ++searchGen_;   // 作废在途异步搜索
  ++previewGen_;  // 作废在途异步预览
  {
    std::lock_guard<std::mutex> lk(previewMtx_);
    previewStop_ = true;
  }
  previewCv_.notify_all();
  if (previewThread_.joinable()) previewThread_.join();
  if (searchThread_.joinable()) searchThread_.join();
  // 先静默 socket：其析构会同步发 disconnected，此时子控件已析构
  if (sock_) {
    sock_->blockSignals(true);
    sock_->close();
  }
  if (hotkey_) hotkey_->stop();
  if (scanThread_.joinable()) scanThread_.join();
}

void MainWindow::buildUi() {
  setWindowTitle(tr("麒麟快搜 · KySearch"));
  resize(1220, 720);

  auto* central = new QWidget(this);
  central->setObjectName(QStringLiteral("rootCanvas"));
  auto* rootLayout = new QVBoxLayout(central);
  rootLayout->setContentsMargins(0, 0, 0, 0);
  rootLayout->setSpacing(0);

  // ---- 顶部命令栏（搜索框 + 模式开关 + 工具区 + 水平分类胶囊）----
  auto* topBar = new QWidget(central);
  topBar->setObjectName(QStringLiteral("topBar"));
  auto* topBarLay = new QVBoxLayout(topBar);
  topBarLay->setContentsMargins(14, 12, 14, 10);
  topBarLay->setSpacing(9);

  auto* top = new QHBoxLayout();
  top->setSpacing(6);
  searchEdit_ = new QLineEdit(topBar);
  searchEdit_->setObjectName(QStringLiteral("searchInput"));
  searchEdit_->setPlaceholderText(
      tr("搜索文件名、拼音，或使用 *.pdf  ext:docx  size:>10mb  dm:today  folder:  content:关键词"));
  searchEdit_->setClearButtonEnabled(true);
  searchEdit_->setMinimumHeight(40);
  searchEdit_->addAction(makeSearchIcon(QColor(120, 134, 156)),
                         QLineEdit::LeadingPosition);
  QFont f = searchEdit_->font();
  f.setPointSize(11);
  searchEdit_->setFont(f);

  pathBtn_ = new QToolButton(topBar);
  pathBtn_->setText(tr("路径"));
  pathBtn_->setToolTip(tr("按全路径搜索（默认只搜文件名）"));
  caseBtn_ = new QToolButton(topBar);
  caseBtn_->setText("Aa");
  caseBtn_->setToolTip(tr("区分大小写"));
  wordBtn_ = new QToolButton(topBar);
  wordBtn_->setText(tr("全字"));
  wordBtn_->setToolTip(tr("全字匹配（边界不是字母/数字/下划线）"));
  regexBtn_ = new QToolButton(topBar);
  regexBtn_->setText(".*");
  regexBtn_->setToolTip(tr("正则模式（RE2，防回溯卡死；原始大小写，可用 (?i)）"));
  for (auto* b : {pathBtn_, caseBtn_, wordBtn_, regexBtn_}) {
    b->setObjectName(QStringLiteral("modeToggle"));
    b->setCheckable(true);
    b->setAutoRaise(false);
    b->setMinimumHeight(34);
    b->setCursor(Qt::PointingHandCursor);
    connect(b, &QToolButton::toggled, this, [this](bool) {
      debounce_->start();
    });
  }

  auto* sep = new QFrame(topBar);
  sep->setObjectName(QStringLiteral("vSep"));
  sep->setFixedSize(1, 22);

  facetsToggleBtn_ = new QToolButton(topBar);
  facetsToggleBtn_->setObjectName(QStringLiteral("utilToggle"));
  facetsToggleBtn_->setText(tr("分布"));
  facetsToggleBtn_->setToolTip(tr("显示/隐藏左侧结果分布面板"));
  facetsToggleBtn_->setCheckable(true);
  facetsToggleBtn_->setChecked(true);
  facetsToggleBtn_->setMinimumHeight(34);
  facetsToggleBtn_->setCursor(Qt::PointingHandCursor);

  previewToggleBtn_ = new QToolButton(topBar);
  previewToggleBtn_->setObjectName(QStringLiteral("utilToggle"));
  previewToggleBtn_->setText(tr("预览"));
  previewToggleBtn_->setToolTip(tr("显示/隐藏右侧预览面板"));
  previewToggleBtn_->setCheckable(true);
  previewToggleBtn_->setChecked(true);
  previewToggleBtn_->setMinimumHeight(34);
  previewToggleBtn_->setCursor(Qt::PointingHandCursor);

  themeToggleBtn_ = new QToolButton(topBar);
  themeToggleBtn_->setObjectName(QStringLiteral("utilBtn"));
  themeToggleBtn_->setText(tr("深色"));
  themeToggleBtn_->setToolTip(tr("快速切换浅色/深色主题"));
  themeToggleBtn_->setMinimumHeight(34);
  themeToggleBtn_->setCursor(Qt::PointingHandCursor);
  connect(themeToggleBtn_, &QToolButton::clicked, this, [this] {
    const int next = (curTheme_ == 2) ? 1 : 2;
    applyTheme(next);
    QSettings s;
    s.setValue("theme", next);
  });

  moreBtn_ = new QToolButton(topBar);
  moreBtn_->setObjectName(QStringLiteral("utilBtn"));
  moreBtn_->setText(QStringLiteral("⋯"));
  moreBtn_->setToolTip(tr("更多操作与设置"));
  moreBtn_->setMinimumHeight(34);
  moreBtn_->setMinimumWidth(36);
  moreBtn_->setCursor(Qt::PointingHandCursor);
  moreBtn_->setPopupMode(QToolButton::InstantPopup);
  auto* moreMenu = new QMenu(moreBtn_);
  auto* themeSub = moreMenu->addMenu(tr("主题"));
  auto* themeGroup = new QActionGroup(this);
  const QStringList themeNames = {tr("跟随系统"), tr("浅色"), tr("深色")};
  for (int i = 0; i < themeNames.size(); ++i) {
    auto* act = themeSub->addAction(themeNames[i]);
    act->setCheckable(true);
    act->setChecked(i == 0);
    act->setActionGroup(themeGroup);
    moreThemeActs_.append(act);
    const int mode = i;
    connect(act, &QAction::triggered, this, [this, mode] {
      applyTheme(mode);
      QSettings s;
      s.setValue("theme", mode);
    });
  }
  moreMenu->addSeparator();
  moreMenu->addAction(tr("重建索引"), this, [this] { rebuildIndex(); });
  moreMenu->addAction(tr("导出结果为 CSV…"), this, [this] { exportCsv(); });
  moreMenu->addAction(tr("守护进程状态…"), this, [this] { showDaemonStatus(); });
  moreMenu->addSeparator();
  moreMenu->addAction(tr("设置…"), this, [this] { openSettings(); });
  moreBtn_->setMenu(moreMenu);

  top->addWidget(searchEdit_, 1);
  top->addSpacing(4);
  top->addWidget(pathBtn_);
  top->addWidget(caseBtn_);
  top->addWidget(wordBtn_);
  top->addWidget(regexBtn_);
  top->addSpacing(2);
  top->addWidget(sep);
  top->addSpacing(2);
  top->addWidget(facetsToggleBtn_);
  top->addWidget(previewToggleBtn_);
  top->addWidget(themeToggleBtn_);
  top->addWidget(moreBtn_);
  topBarLay->addLayout(top);

  // ---- 水平类型过滤胶囊条 ----
  auto* catLay = new QHBoxLayout();
  catLay->setContentsMargins(0, 0, 0, 0);
  catLay->setSpacing(6);
  catGroup_ = new QButtonGroup(this);
  catGroup_->setExclusive(true);
  struct Cat { const char* label; const char* syntax; };
  const Cat cats[] = {
      {QT_TRANSLATE_NOOP("MainWindow", "全部"), ""},
      {QT_TRANSLATE_NOOP("MainWindow", "文件夹"), "type:dir"},
      {QT_TRANSLATE_NOOP("MainWindow", "文档"), "ext:doc,docx,wps,rtf,odt"},
      {QT_TRANSLATE_NOOP("MainWindow", "表格"), "ext:xls,xlsx,et,csv,ods"},
      {QT_TRANSLATE_NOOP("MainWindow", "演示"), "ext:ppt,pptx,dps,odp"},
      {"PDF", "ext:pdf"},
      {QT_TRANSLATE_NOOP("MainWindow", "图片"),
       "ext:jpg,jpeg,png,gif,bmp,webp,svg,tiff,heic,ico"},
      {QT_TRANSLATE_NOOP("MainWindow", "视频"),
       "ext:mp4,mkv,avi,mov,wmv,flv,ts,webm,m4v"},
      {QT_TRANSLATE_NOOP("MainWindow", "音频"),
       "ext:mp3,wav,flac,ape,aac,ogg,wma,m4a"},
      {QT_TRANSLATE_NOOP("MainWindow", "压缩文件"),
       "ext:zip,rar,7z,tar,gz,bz2,xz,iso"},
  };
  for (int i = 0; i < (int)(sizeof(cats) / sizeof(cats[0])); ++i) {
    auto* btn = new QPushButton(tr(cats[i].label), topBar);
    btn->setObjectName(QStringLiteral("catPill"));
    btn->setCheckable(true);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setProperty("syntax", QString::fromLatin1(cats[i].syntax));
    if (cats[i].syntax[0])
      btn->setToolTip(tr("%1（%2）").arg(tr(cats[i].label)).arg(cats[i].syntax));
    catGroup_->addButton(btn, i);
    catButtons_.append(btn);
    catLay->addWidget(btn);
  }
  catButtons_[0]->setChecked(true);
  catLay->addStretch(1);
  topBarLay->addLayout(catLay);

  connect(catGroup_,
          static_cast<void (QButtonGroup::*)(int)>(&QButtonGroup::buttonClicked),
          this, [this](int id) {
            if (id < 0 || id >= catButtons_.size()) return;
            const QString syn = catButtons_[id]->property("syntax").toString();
            if (syn == typeFilter_) return;
            typeFilter_ = syn;
            debounce_->start();
          });
  // 自动化测试钩子：KYSEARCH_GUI_TYPE=<行号> 程序化选择分类
  if (const char* tn = std::getenv("KYSEARCH_GUI_TYPE")) {
    const int row = std::atoi(tn);
    if (row >= 0 && row < catButtons_.size())
      QTimer::singleShot(500, this, [this, row] { catButtons_[row]->click(); });
  }

  rootLayout->addWidget(topBar);

  // ---- 主工作区：三栏无边框卡片 QSplitter ----
  auto* bodyHost = new QWidget(central);
  auto* bodyLay = new QVBoxLayout(bodyHost);
  bodyLay->setContentsMargins(12, 10, 12, 10);
  bodyLay->setSpacing(0);

  splitter_ = new QSplitter(Qt::Horizontal, bodyHost);
  splitter_->setObjectName(QStringLiteral("mainSplitter"));
  splitter_->setHandleWidth(10);
  splitter_->setChildrenCollapsible(false);

  // 1) 左侧：结果分布卡片
  facetsPanel_ = new QWidget(splitter_);
  facetsPanel_->setObjectName(QStringLiteral("sideCard"));
  facetsPanel_->setMinimumWidth(168);
  auto* facetsLay = new QVBoxLayout(facetsPanel_);
  facetsLay->setContentsMargins(10, 10, 10, 10);
  facetsLay->setSpacing(6);
  auto* facetTitle = new QLabel(tr("结果分布"), facetsPanel_);
  facetTitle->setObjectName(QStringLiteral("cardHeader"));
  facetsLay->addWidget(facetTitle);
  facetList_ = new QListWidget(facetsPanel_);
  facetList_->setObjectName(QStringLiteral("facetList"));
  facetList_->setFrameShape(QFrame::NoFrame);
  facetList_->setWordWrap(true);
  facetList_->setSpacing(1);
  facetsLay->addWidget(facetList_, 1);
  connect(facetList_, &QListWidget::itemClicked, this,
          [this](QListWidgetItem* it) {
            applyFacet(it->data(Qt::UserRole).toString());
          });

  // 2) 中央：结果列表主卡片
  auto* tableCard = new QWidget(splitter_);
  tableCard->setObjectName(QStringLiteral("tableCard"));
  auto* tableLay = new QVBoxLayout(tableCard);
  tableLay->setContentsMargins(0, 0, 0, 0);
  tableLay->setSpacing(0);

  model_ = new ResultModel(this);
  highlightDelegate_ = new HighlightDelegate(this);
  view_ = new QTableView(tableCard);
  view_->setObjectName(QStringLiteral("resultTable"));
  view_->setFrameShape(QFrame::NoFrame);
  view_->setModel(model_);
  view_->setItemDelegate(highlightDelegate_);
  view_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  view_->setSelectionBehavior(QAbstractItemView::SelectRows);
  view_->setSelectionMode(QAbstractItemView::ExtendedSelection);
  view_->setAlternatingRowColors(true);
  view_->setShowGrid(false);
  view_->setWordWrap(false);
  view_->setTextElideMode(Qt::ElideMiddle);
  view_->setMouseTracking(true);
  view_->setIconSize(QSize(20, 20));
  view_->setDragEnabled(true);
  view_->setDragDropMode(QAbstractItemView::DragOnly);
  view_->verticalHeader()->setVisible(false);
  view_->verticalHeader()->setDefaultSectionSize(34);
  view_->horizontalHeader()->setHighlightSections(false);
  view_->horizontalHeader()->setStretchLastSection(false);
  view_->horizontalHeader()->setSortIndicatorShown(false);
  view_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  view_->setColumnWidth(0, 200);
  view_->setColumnWidth(2, 74);
  view_->setColumnWidth(3, 124);
  view_->setColumnWidth(4, 54);
  view_->setContextMenuPolicy(Qt::CustomContextMenu);
  tableLay->addWidget(view_, 1);

  // 3) 右侧：预览卡片（文件头信息 + 快捷操作 + 内容预览）
  previewPanel_ = new QWidget(splitter_);
  previewPanel_->setObjectName(QStringLiteral("sideCard"));
  previewPanel_->setMinimumWidth(280);
  auto* prevLay = new QVBoxLayout(previewPanel_);
  prevLay->setContentsMargins(12, 12, 12, 12);
  prevLay->setSpacing(10);

  previewHeader_ = new QWidget(previewPanel_);
  previewHeader_->setObjectName(QStringLiteral("previewHeader"));
  auto* phLay = new QVBoxLayout(previewHeader_);
  phLay->setContentsMargins(0, 0, 0, 8);
  phLay->setSpacing(8);

  auto* phTop = new QHBoxLayout();
  phTop->setSpacing(10);
  previewIconLabel_ = new QLabel(previewHeader_);
  previewIconLabel_->setFixedSize(36, 36);
  previewIconLabel_->setAlignment(Qt::AlignCenter);
  auto* phMetaCol = new QVBoxLayout();
  phMetaCol->setContentsMargins(0, 0, 0, 0);
  phMetaCol->setSpacing(2);
  previewTitleLabel_ = new QLabel(previewHeader_);
  previewTitleLabel_->setObjectName(QStringLiteral("previewTitle"));
  previewTitleLabel_->setWordWrap(true);
  previewMetaLabel_ = new QLabel(previewHeader_);
  previewMetaLabel_->setObjectName(QStringLiteral("previewMeta"));
  previewMetaLabel_->setWordWrap(true);
  phMetaCol->addWidget(previewTitleLabel_);
  phMetaCol->addWidget(previewMetaLabel_);
  phTop->addWidget(previewIconLabel_, 0, Qt::AlignTop);
  phTop->addLayout(phMetaCol, 1);
  phLay->addLayout(phTop);

  auto* phBtns = new QHBoxLayout();
  phBtns->setSpacing(6);
  auto* openBtn = new QPushButton(tr("打开"), previewHeader_);
  openBtn->setObjectName(QStringLiteral("actionPillPrimary"));
  openBtn->setCursor(Qt::PointingHandCursor);
  connect(openBtn, &QPushButton::clicked, this, [this] { openSelected(false); });
  auto* folderBtn = new QPushButton(tr("所在文件夹"), previewHeader_);
  folderBtn->setObjectName(QStringLiteral("actionPill"));
  folderBtn->setCursor(Qt::PointingHandCursor);
  connect(folderBtn, &QPushButton::clicked, this, [this] { openSelected(true); });
  auto* copyBtn = new QPushButton(tr("复制路径"), previewHeader_);
  copyBtn->setObjectName(QStringLiteral("actionPill"));
  copyBtn->setCursor(Qt::PointingHandCursor);
  connect(copyBtn, &QPushButton::clicked, this, [this] { copyPaths(); });
  phBtns->addWidget(openBtn);
  phBtns->addWidget(folderBtn);
  phBtns->addWidget(copyBtn);
  phBtns->addStretch(1);
  phLay->addLayout(phBtns);
  previewHeader_->setVisible(false);
  prevLay->addWidget(previewHeader_);

  previewStack_ = new QStackedWidget(previewPanel_);
  previewText_ = new QPlainTextEdit(previewStack_);
  previewText_->setObjectName(QStringLiteral("previewText"));
  previewText_->setReadOnly(true);
  QFont monoFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
  monoFont.setPointSize(10);
  previewText_->setFont(monoFont);
  previewImage_ = new QLabel(previewStack_);
  previewImage_->setObjectName(QStringLiteral("previewImage"));
  previewImage_->setAlignment(Qt::AlignCenter);
  previewInfo_ = new QLabel(previewStack_);
  previewInfo_->setObjectName(QStringLiteral("previewInfo"));
  previewInfo_->setAlignment(Qt::AlignCenter);
  previewInfo_->setWordWrap(true);
  previewInfo_->setMargin(16);
  previewInfo_->setText(tr("选择一行查看预览"));
  previewStack_->addWidget(previewInfo_);
  previewStack_->addWidget(previewText_);
  previewStack_->addWidget(previewImage_);
  prevLay->addWidget(previewStack_, 1);

  splitter_->addWidget(facetsPanel_);
  splitter_->addWidget(tableCard);
  splitter_->addWidget(previewPanel_);
  splitter_->setStretchFactor(0, 0);
  splitter_->setStretchFactor(1, 1);
  splitter_->setStretchFactor(2, 0);
  splitter_->setSizes({180, 720, 296});

  bodyLay->addWidget(splitter_, 1);
  rootLayout->addWidget(bodyHost, 1);
  setCentralWidget(central);

  connect(facetsToggleBtn_, &QToolButton::toggled, this, [this](bool on) {
    facetsPanel_->setVisible(on);
    if (on) updateFacets();
  });
  connect(previewToggleBtn_, &QToolButton::toggled, this, [this](bool on) {
    previewPanel_->setVisible(on);
    if (on) updatePreview();
  });
  connect(view_->selectionModel(), &QItemSelectionModel::selectionChanged,
          this, [this] { updatePreview(); });

  // ---- 状态栏 ----
  statusBar()->setSizeGripEnabled(false);
  leftStatus_ = new QLabel(this);
  leftStatus_->setObjectName(QStringLiteral("statusLeft"));
  rightStatus_ = new QLabel(this);
  rightStatus_->setObjectName(QStringLiteral("statusBadge"));
  statusBar()->addWidget(leftStatus_, 1);
  statusBar()->addPermanentWidget(rightStatus_);
  leftStatus_->setText(tr("⟳ 正在初始化…"));

  // ---- 搜索历史 ----
  historyModel_ = new QStringListModel(this);
  QSettings st;
  historyModel_->setStringList(st.value("history").toStringList());
  completer_ = new QCompleter(historyModel_, this);
  completer_->setCaseSensitivity(Qt::CaseInsensitive);
  completer_->setCompletionMode(QCompleter::InlineCompletion);
  searchEdit_->setCompleter(completer_);

  // ---- 行为 ----
  debounce_ = new QTimer(this);
  debounce_->setInterval(120);
  debounce_->setSingleShot(true);
  connect(searchEdit_, &QLineEdit::textChanged, debounce_,
          qOverload<>(&QTimer::start));
  connect(debounce_, &QTimer::timeout, this, &MainWindow::onDebouncedSearch);
  connect(searchEdit_, &QLineEdit::returnPressed, this,
          &MainWindow::onReturnPressed);

  // 远程模式滚动到底部自动加载下一页
  connect(view_->verticalScrollBar(), &QScrollBar::valueChanged, this,
          [this](int val) {
            if (!opt_.remote || remoteLoadingMore_ || remoteFirstPagePending_)
              return;
            if (!sock_ || sock_->state() != QLocalSocket::ConnectedState) return;
            auto* sb = view_->verticalScrollBar();
            if (sb->maximum() > 0 && val >= sb->maximum() - 20 &&
                model_->rowCount() < remoteTotal_) {
              sendRemoteSearch(model_->rowCount());
            }
          });

  connect(view_, &QTableView::doubleClicked, this,
          [this](const QModelIndex&) { openSelected(false); });
  connect(view_, &QTableView::customContextMenuRequested, this,
          [&](const QPoint& pos) {
            QMenu menu(this);
            menu.addAction(tr("打开"), this, [this] { openSelected(false); });
            menu.addAction(tr("打开所在文件夹"), this,
                           [this] { openSelected(true); });
            menu.addSeparator();
            menu.addAction(tr("复制路径"), this, [this] { copyPaths(); });
            menu.addAction(tr("删除到回收站"), this,
                           [this] { trashSelected(); });
            menu.exec(view_->viewport()->mapToGlobal(pos));
          });

  // 键盘优先（学 Everything）
  auto* scOpen = new QShortcut(Qt::Key_Return, view_);
  connect(scOpen, &QShortcut::activated, this, [this] { openSelected(false); });
  auto* scFolder = new QShortcut(QKeySequence("Ctrl+Return"), view_);
  connect(scFolder, &QShortcut::activated, this, [this] { openSelected(true); });
  auto* scCopy = new QShortcut(QKeySequence::Copy, view_);
  connect(scCopy, &QShortcut::activated, this, [this] { copyPaths(); });
  auto* scTrash = new QShortcut(QKeySequence(Qt::Key_Delete), view_);
  connect(scTrash, &QShortcut::activated, this, [this] { trashSelected(); });

  // 列排序（表头点击）
  view_->horizontalHeader()->setSectionsClickable(true);
  connect(view_->horizontalHeader(), &QHeaderView::sectionClicked, this,
          [this](int col) {
            if (col == sortCol_)
              sortOrder_ = (sortOrder_ == Qt::AscendingOrder)
                               ? Qt::DescendingOrder
                               : Qt::AscendingOrder;
            else {
              sortCol_ = col;
              sortOrder_ = Qt::AscendingOrder;
            }
            view_->horizontalHeader()->setSortIndicatorShown(true);
            view_->horizontalHeader()->setSortIndicator(sortCol_, sortOrder_);
            if (opt_.remote) {
              runRemoteSearch();
            } else {
              model_->applySort(sortCol_, sortOrder_);
              updateFacets();
            }
          });
}

void MainWindow::setupTray() {
  // 无托盘环境静默跳过（自动化测试可用 KYSEARCH_TRAY_FORCE=1 强制构建）
  if (!qEnvironmentVariableIsSet("KYSEARCH_TRAY_FORCE") &&
      !QSystemTrayIcon::isSystemTrayAvailable())
    return;
  tray_ = new QSystemTrayIcon(QIcon::fromTheme("system-search"), this);
  tray_->setToolTip(tr("麒麟快搜 · KySearch（Ctrl+Alt+K 唤起）"));
  trayMenu_ = new QMenu(this);

  // 状态行（禁用态；aboutToShow 时与状态栏同步）
  trayStatusAct_ = trayMenu_->addAction(tr("麒麟快搜"));
  trayStatusAct_->setEnabled(false);
  trayMenu_->addSeparator();

  trayMenu_->addAction(QIcon::fromTheme("edit-find"),
                       tr("显示搜索窗口\tCtrl+Alt+K"), this, [this] {
                         show();
                         raise();
                         activateWindow();
                         searchEdit_->setFocus();
                         searchEdit_->selectAll();
                       });

  trayHistoryMenu_ =
      trayMenu_->addMenu(QIcon::fromTheme("document-open-recent"), tr("最近搜索"));

  // 快捷过滤：直接下发过滤器语法，点击即搜
  auto* presetMenu = trayMenu_->addMenu(QIcon::fromTheme("system-search"),
                                        tr("快捷过滤"));
  const QVector<QPair<QString, QString>> presets = {
      {tr("今天修改"), QStringLiteral("dm:today")},
      {tr("最近 7 天"), QStringLiteral("dm:7d")},
      {tr("大文件（>100MB）"), QStringLiteral("size:>100mb")},
      {tr("文档"), QStringLiteral(
           "ext:doc,docx,pdf,ppt,pptx,xls,xlsx,txt,md,wps,et,dps")},
      {tr("图片"), QStringLiteral("ext:jpg,jpeg,png,gif,bmp,webp,svg,tiff,heic")},
      {tr("视频"), QStringLiteral("ext:mp4,mkv,avi,mov,wmv,flv,ts,webm")},
      {tr("仅文件夹"), QStringLiteral("type:dir")},
      {tr("最近下载"), QStringLiteral("path:") +
                           QFileInfo(QStandardPaths::writableLocation(
                                         QStandardPaths::DownloadLocation))
                               .fileName()
                               .toLower()},
  };
  for (const auto& p : presets)
    presetMenu->addAction(p.first, this,
                          [this, q = p.second] { applyTrayPreset(q); });

  trayMenu_->addSeparator();

  trayMenu_->addAction(QIcon::fromTheme("view-refresh"), tr("重建索引"), this,
                       [this] { rebuildIndex(); });

  trayMenu_->addAction(QIcon::fromTheme("utilities-system-monitor"),
                       tr("守护进程状态…"), this, [this] { showDaemonStatus(); });

  trayThemeMenu_ =
      trayMenu_->addMenu(QIcon::fromTheme("preferences-desktop-theme"),
                         tr("主题"));
  const QStringList themeNames = {tr("跟随系统"), tr("浅色"), tr("深色")};
  for (int i = 0; i < themeNames.size(); ++i) {
    QAction* act = trayThemeMenu_->addAction(themeNames[i]);
    act->setCheckable(true);
    act->setData(i);
    const int mode = i;
    connect(act, &QAction::triggered, this, [this, mode] {
      applyTheme(mode);
      QSettings s;
      s.setValue("theme", mode);
    });
  }

  // 开机自启：界面（desktop 文件）+ 后台索引服务（systemd 用户服务）
  auto* autoMenu = trayMenu_->addMenu(QIcon::fromTheme("preferences-system-login"),
                                      tr("开机自启"));
  trayAutoGuiAct_ = autoMenu->addAction(tr("搜索界面"), this, [this] {
    set_gui_autostart(trayAutoGuiAct_->isChecked());
    leftStatus_->setText(trayAutoGuiAct_->isChecked()
                             ? tr("✓ 已开机自启：搜索界面")
                             : tr("○ 已取消开机自启：搜索界面"));
  });
  trayAutoGuiAct_->setCheckable(true);
  trayAutoDaemonAct_ = autoMenu->addAction(tr("后台索引守护进程"), this, [this] {
    const bool on = trayAutoDaemonAct_->isChecked();
    const int rc = set_daemon_autostart(on);
    if (rc != 0)
      leftStatus_->setText(tr("✗ 切换守护进程自启失败（rc=%1，"
                              "需以 systemd 用户服务方式安装 kysearchd）").arg(rc));
    else
      leftStatus_->setText(on ? tr("✓ 已开机自启：后台索引守护进程")
                              : tr("○ 已取消开机自启：后台索引守护进程"));
  });
  trayAutoDaemonAct_->setCheckable(true);

  trayMenu_->addAction(QIcon::fromTheme("preferences-system"), tr("设置…"),
                       this, [this] { openSettings(); });
  trayMenu_->addSeparator();
  trayMenu_->addAction(QIcon::fromTheme("application-exit"), tr("退出"), this,
                       [this] {
                         forceQuit_ = true;
                         close();
                       });

  tray_->setContextMenu(trayMenu_);
  connect(trayMenu_, &QMenu::aboutToShow, this, &MainWindow::refreshTrayMenu);

  // 单击 = 显示并聚焦（不 toggle，避免误触隐藏）；双击保持原 toggle 行为
  connect(tray_, &QSystemTrayIcon::activated, this,
          [this](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger) {
              show();
              raise();
              activateWindow();
              searchEdit_->setFocus();
              searchEdit_->selectAll();
            } else if (r == QSystemTrayIcon::DoubleClick) {
              onHotkeyActivated();
            }
          });

  // 状态栏文本低频轮询同步到气泡（状态栏无变更信号，5s 足够）
  auto* tipTimer = new QTimer(this);
  connect(tipTimer, &QTimer::timeout, this, &MainWindow::refreshTrayTooltip);
  tipTimer->start(5000);

  tray_->show();
  refreshTrayTooltip();

  // 自动化验证钩子：打印菜单结构（含动态刷新后的最近搜索）+ 可选渲染截图
  if (qEnvironmentVariableIsSet("KYSEARCH_TRAY_DEBUG")) {
    refreshTrayMenu();
    std::fprintf(stderr, "[tray] tooltip: %s\n",
                 tray_->toolTip().toUtf8().constData());
    std::function<void(QMenu*, int)> dump = [&](QMenu* m, int depth) {
      for (QAction* a : m->actions()) {
        if (a->isSeparator()) {
          std::fprintf(stderr, "%*s----\n", depth * 2, "");
          continue;
        }
        std::fprintf(stderr, "%*s%s%s\n", depth * 2, "",
                     a->text().toUtf8().constData(),
                     a->menu() ? " >" : (a->isEnabled() ? "" : " (disabled)"));
        if (a->menu()) dump(a->menu(), depth + 1);
      }
    };
    dump(trayMenu_, 1);
    if (const char* shot = std::getenv("KYSEARCH_TRAY_SHOT")) {
      trayMenu_->resize(trayMenu_->sizeHint());
      trayMenu_->grab().save(QString::fromLocal8Bit(shot));
    }
  }
}

void MainWindow::refreshTrayMenu() {
  // 状态行复用状态栏文本（远程/本地双模式均实时）
  const QString st = leftStatus_->text();
  trayStatusAct_->setText(st.isEmpty() ? tr("麒麟快搜 · KySearch") : st);

  // 最近搜索：最近 5 条，点击开窗即搜
  trayHistoryMenu_->clear();
  const QStringList hist = historyModel_->stringList().mid(0, 5);
  if (hist.isEmpty()) {
    QAction* a = trayHistoryMenu_->addAction(tr("（暂无记录）"));
    a->setEnabled(false);
  } else {
    for (const QString& h : hist)
      trayHistoryMenu_->addAction(h, this,
                                  [this, q = h] { applyTrayPreset(q); });
  }

  for (QAction* a : trayThemeMenu_->actions())
    a->setChecked(a->data().toInt() == curTheme_);

  // 开机自启勾选与实际状态同步（每次打开即时反映）
  trayAutoGuiAct_->setChecked(QFile::exists(gui_autostart_file()));
  trayAutoDaemonAct_->setChecked(daemon_autostart_enabled());
  refreshTrayTooltip();
}

// 守护进程状态对话框：独立短连接查询 STATUS，不影响主窗口远程会话
void MainWindow::showDaemonStatus() {
  QDialog dlg(this);
  dlg.setWindowTitle(tr("守护进程状态"));
  auto* txt = new QPlainTextEdit(&dlg);
  txt->setReadOnly(true);
  auto* bb = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
  connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  auto* lay = new QVBoxLayout(&dlg);
  lay->addWidget(txt, 1);
  lay->addWidget(bb, 0, Qt::AlignRight);
  dlg.resize(560, 340);

  QString line;
  QLocalSocket s;
  s.connectToServer(opt_.socket);
  if (s.waitForConnected(1000)) {
    s.write("STATUS\n");
    s.waitForBytesWritten(500);
    for (int i = 0; i < 20 && s.state() == QLocalSocket::ConnectedState; ++i) {
      if (!s.waitForReadyRead(200)) break;
      line += QString::fromUtf8(s.readAll());
      if (line.contains('\n')) break;
    }
  }
  QString body;
  if (line.startsWith(QStringLiteral("OK "))) {
    QHash<QString, QString> kv;
    for (const QString& p : line.mid(3).trimmed().split(' ')) {
      const auto e = p.split('=');
      if (e.size() == 2) kv[e[0]] = e[1];
    }
    const QString be = kv.value(QStringLiteral("backend"));
    QString beName;
    if (be == QStringLiteral("fanotify"))
      beName = tr("fanotify（文件系统级实时，最优）");
    else if (be == QStringLiteral("inotify"))
      beName = tr("inotify（目录级实时）");
    else if (be == QStringLiteral("rescan"))
      beName = tr("定时对账（降级模式）");
    else
      beName = be;
    const qint64 up = kv.value(QStringLiteral("uptime")).toLongLong();
    QString upStr;
    if (up >= 86400) upStr = tr("%1 天 %2 小时").arg(up / 86400).arg(up % 86400 / 3600);
    else if (up >= 3600) upStr = tr("%1 小时 %2 分").arg(up / 3600).arg(up % 3600 / 60);
    else if (up >= 60) upStr = tr("%1 分 %2 秒").arg(up / 60).arg(up % 60);
    else upStr = tr("%1 秒").arg(up);
    body = tr("状态：● 运行中\n") +
           tr("连接：%1\n").arg(opt_.socket) +
           tr("索引条目：%1\n").arg(kv.value(QStringLiteral("entries"))) +
           tr("实时监控：%1\n").arg(beName) +
           tr("运行时长：%1\n").arg(upStr) +
           tr("索引根目录：\n  %1")
               .arg(QString(kv.value(QStringLiteral("roots")))
                        .replace(',', tr("\n  ")));
  } else {
    body = tr("✗ 守护进程未运行或无法连接\n\n连接：%1\n\n"
              "启动方式（任选其一）：\n"
              "  systemctl --user enable --now kysearch\n"
              "  kysearchd --config ~/.config/kysearch/kysearchd.conf")
               .arg(opt_.socket);
    if (!opt_.remote)
      body += tr("\n\n提示：当前界面为本地快照模式，守护进程可提供实时索引。");
  }
  txt->setPlainText(body);
  dlg.exec();
}

void MainWindow::refreshTrayTooltip() {
  if (!tray_) return;
  QString tip = tr("麒麟快搜 · KySearch（Ctrl+Alt+K 唤起）");
  const QString st = leftStatus_->text();
  if (!st.isEmpty()) tip += '\n' + st;
  tray_->setToolTip(tip);
  if (qEnvironmentVariableIsSet("KYSEARCH_TRAY_DEBUG"))
    std::fprintf(stderr, "[tray] tip refresh: %s\n",
                 tip.replace('\n', " | ").toUtf8().constData());
}

void MainWindow::applyTrayPreset(const QString& query) {
  show();
  raise();
  activateWindow();
  setQueryForTest(query);  // 设置查询词并立即执行（不等防抖）
  searchEdit_->setFocus();
}

void MainWindow::setupHotkey() {
  hotkey_ = new GlobalHotkey(this);
  connect(hotkey_, &GlobalHotkey::activated, this,
          &MainWindow::onHotkeyActivated, Qt::QueuedConnection);
  connect(hotkey_, &GlobalHotkey::failed, this, &MainWindow::onHotkeyFailed,
          Qt::QueuedConnection);
  hotkey_->start();
}

void MainWindow::toggleVisibility() { onHotkeyActivated(); }

void MainWindow::onHotkeyActivated() {
  if (qEnvironmentVariableIsSet("KYSEARCH_HOTKEY_DEBUG"))
    std::fprintf(stderr, "[hotkey] activated, visible=%d -> %d\n", isVisible(),
                 !isVisible());
  if (isVisible()) {
    hide();
  } else {
    show();
    raise();
    activateWindow();
    searchEdit_->setFocus();
    searchEdit_->selectAll();
  }
}

void MainWindow::onHotkeyFailed(const QString& reason) {
  leftStatus_->setText(tr("○ 热键不可用：%1").arg(reason));
}

void MainWindow::applyTheme(int mode) {
  curTheme_ = mode;  // 托盘主题菜单勾选状态
  const bool dark = (mode == 2);
  if (highlightDelegate_) highlightDelegate_->setDarkTheme(dark);
  if (themeToggleBtn_)
    themeToggleBtn_->setText(dark ? tr("浅色") : tr("深色"));
  for (int i = 0; i < moreThemeActs_.size(); ++i)
    moreThemeActs_[i]->setChecked(i == mode);

  if (dark) {  // 现代深色（Slate Deep）
    QPalette p;
    const QColor window(17, 19, 24), base(26, 29, 36), text(237, 242, 247);
    const QColor dim(148, 163, 184), hl(30, 58, 95), btn(36, 40, 50);
    p.setColor(QPalette::Window, window);
    p.setColor(QPalette::WindowText, text);
    p.setColor(QPalette::Base, base);
    p.setColor(QPalette::AlternateBase, QColor(30, 34, 43));
    p.setColor(QPalette::Text, text);
    p.setColor(QPalette::Button, btn);
    p.setColor(QPalette::ButtonText, text);
    p.setColor(QPalette::Highlight, hl);
    p.setColor(QPalette::HighlightedText, QColor(248, 250, 252));
    p.setColor(QPalette::ToolTipBase, base);
    p.setColor(QPalette::ToolTipText, text);
    p.setColor(QPalette::PlaceholderText, dim);
    p.setColor(QPalette::Disabled, QPalette::Text, dim);
    QApplication::setPalette(p);
    qApp->setStyleSheet(QStringLiteral(
        "QMainWindow, QDialog, QWidget#rootCanvas { background-color: #111318; color: #edf2f7; }"
        "QWidget#topBar { background-color: #171a21; border-bottom: 1px solid #262b36; }"
        "QFrame#vSep { background-color: #2a303d; }"
        "QMenu { background-color: #1a1d24; color: #edf2f7; border: 1px solid #2e3442; border-radius: 8px; padding: 5px; }"
        "QMenu::item { padding: 6px 20px; border-radius: 5px; }"
        "QMenu::item:selected { background-color: #2563eb; color: #ffffff; }"
        "QMenu::separator { height: 1px; background-color: #2a2f3a; margin: 4px 8px; }"
        "QToolTip { background-color: #1f2430; color: #edf2f7; border: 1px solid #333a4a; padding: 4px 8px; border-radius: 5px; }"
        "QLineEdit#searchInput {"
        "  background-color: #111318; color: #f8fafc; border: 1.5px solid #2b3140;"
        "  border-radius: 10px; padding: 6px 12px; selection-background-color: #3b82f6;"
        "}"
        "QLineEdit#searchInput:focus { border: 1.5px solid #3b82f6; background-color: #141820; }"
        "QToolButton#modeToggle, QToolButton#utilToggle, QToolButton#utilBtn {"
        "  background-color: #1e222b; color: #cbd5e1; border: 1px solid #2d3342;"
        "  border-radius: 8px; padding: 4px 11px; font-weight: 500;"
        "}"
        "QToolButton#modeToggle:hover, QToolButton#utilToggle:hover, QToolButton#utilBtn:hover {"
        "  background-color: #262b38; border-color: #3f475b; color: #f8fafc;"
        "}"
        "QToolButton#modeToggle:checked {"
        "  background-color: #2563eb; color: #ffffff; border-color: #3b82f6;"
        "}"
        "QToolButton#utilToggle:checked {"
        "  background-color: #1e2d4a; color: #93c5fd; border-color: #3b82f6;"
        "}"
        "QPushButton#catPill {"
        "  background-color: #1c2029; color: #94a3b8; border: 1px solid #272c38;"
        "  border-radius: 13px; padding: 4px 13px; font-size: 12px; font-weight: 500;"
        "}"
        "QPushButton#catPill:hover { background-color: #252b37; color: #e2e8f0; border-color: #384052; }"
        "QPushButton#catPill:checked {"
        "  background-color: #3b82f6; color: #ffffff; border-color: #3b82f6; font-weight: 600;"
        "}"
        "QSplitter#mainSplitter::handle { background-color: transparent; }"
        "QWidget#sideCard, QWidget#tableCard {"
        "  background-color: #1a1d24; border: 1px solid #282d38; border-radius: 10px;"
        "}"
        "QLabel#cardHeader {"
        "  color: #94a3b8; font-weight: 600; font-size: 12px; padding: 2px 4px 4px 4px;"
        "}"
        "QListWidget#facetList {"
        "  background-color: transparent; color: #cbd5e1; border: none; outline: 0;"
        "}"
        "QListWidget#facetList::item { padding: 6px 10px; border-radius: 6px; margin: 1px 0px; }"
        "QListWidget#facetList::item:hover { background-color: #232834; color: #f8fafc; }"
        "QListWidget#facetList::item:selected { background-color: #2563eb; color: #ffffff; }"
        "QTableView#resultTable {"
        "  background-color: #1a1d24; alternate-background-color: #1e222b;"
        "  color: #edf2f7; border: none; border-radius: 9px;"
        "  selection-background-color: #1e3a5f; selection-color: #f8fafc; outline: 0;"
        "}"
        "QTableView#resultTable::item { padding: 4px 8px; }"
        "QTableView#resultTable::item:hover { background-color: #232936; }"
        "QHeaderView::section {"
        "  background-color: #161920; color: #94a3b8; border: none;"
        "  border-bottom: 1px solid #282d38; padding: 8px 10px; font-weight: 600; font-size: 12px;"
        "}"
        "QHeaderView::section:hover { background-color: #1f2430; color: #edf2f7; }"
        "QWidget#previewHeader { border-bottom: 1px solid #262b36; }"
        "QLabel#previewTitle { color: #f8fafc; font-weight: 600; font-size: 13px; }"
        "QLabel#previewMeta { color: #94a3b8; font-size: 11px; }"
        "QPushButton#actionPillPrimary {"
        "  background-color: #2563eb; color: #ffffff; border: none;"
        "  border-radius: 6px; padding: 5px 12px; font-size: 12px; font-weight: 500;"
        "}"
        "QPushButton#actionPillPrimary:hover { background-color: #3b82f6; }"
        "QPushButton#actionPill {"
        "  background-color: #232834; color: #cbd5e1; border: 1px solid #303746;"
        "  border-radius: 6px; padding: 4px 10px; font-size: 12px;"
        "}"
        "QPushButton#actionPill:hover { background-color: #2c3342; color: #f8fafc; }"
        "QPlainTextEdit#previewText {"
        "  background-color: #13161c; color: #e2e8f0; border: 1px solid #252a35;"
        "  border-radius: 8px; padding: 8px;"
        "}"
        "QLabel#previewInfo, QLabel#previewImage {"
        "  color: #94a3b8; background-color: #13161c; border: 1px solid #252a35; border-radius: 8px;"
        "}"
        "QStatusBar {"
        "  background-color: #14171d; color: #94a3b8; border-top: 1px solid #242934;"
        "  min-height: 28px; padding: 2px 12px;"
        "}"
        "QLabel#statusLeft { color: #94a3b8; font-size: 12px; }"
        "QLabel#statusBadge {"
        "  background-color: #1f2532; color: #93c5fd; border: 1px solid #2c3548;"
        "  border-radius: 10px; padding: 2px 10px; font-size: 12px; font-weight: 500;"
        "}"
        "QScrollBar:vertical { background: transparent; width: 8px; margin: 2px; }"
        "QScrollBar::handle:vertical { background: #333a4a; border-radius: 4px; min-height: 28px; }"
        "QScrollBar::handle:vertical:hover { background: #475269; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }"
        "QScrollBar:horizontal { background: transparent; height: 8px; margin: 2px; }"
        "QScrollBar::handle:horizontal { background: #333a4a; border-radius: 4px; min-width: 28px; }"
        "QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0px; }"));
  } else {  // 现代浅色（Spotlight / Fluent Light）
    QPalette p = defaultPalette_;
    p.setColor(QPalette::Window, QColor(243, 245, 249));
    p.setColor(QPalette::WindowText, QColor(15, 23, 42));
    p.setColor(QPalette::Base, QColor(255, 255, 255));
    p.setColor(QPalette::AlternateBase, QColor(248, 250, 252));
    p.setColor(QPalette::Text, QColor(15, 23, 42));
    p.setColor(QPalette::Highlight, QColor(219, 234, 254));
    p.setColor(QPalette::HighlightedText, QColor(30, 58, 138));
    QApplication::setPalette(p);
    qApp->setStyleSheet(QStringLiteral(
        "QMainWindow, QDialog, QWidget#rootCanvas { background-color: #f3f5f9; color: #0f172a; }"
        "QWidget#topBar { background-color: #ffffff; border-bottom: 1px solid #e2e8f0; }"
        "QFrame#vSep { background-color: #e2e8f0; }"
        "QMenu { background-color: #ffffff; color: #0f172a; border: 1px solid #cbd5e1; border-radius: 8px; padding: 5px; }"
        "QMenu::item { padding: 6px 20px; border-radius: 5px; }"
        "QMenu::item:selected { background-color: #2563eb; color: #ffffff; }"
        "QMenu::separator { height: 1px; background-color: #e2e8f0; margin: 4px 8px; }"
        "QToolTip { background-color: #0f172a; color: #f8fafc; border: none; padding: 4px 8px; border-radius: 5px; }"
        "QLineEdit#searchInput {"
        "  background-color: #f8fafc; color: #0f172a; border: 1.5px solid #cbd5e1;"
        "  border-radius: 10px; padding: 6px 12px; selection-background-color: #2563eb;"
        "}"
        "QLineEdit#searchInput:focus { border: 1.5px solid #2563eb; background-color: #ffffff; }"
        "QToolButton#modeToggle, QToolButton#utilToggle, QToolButton#utilBtn {"
        "  background-color: #f8fafc; color: #334155; border: 1px solid #d5dde8;"
        "  border-radius: 8px; padding: 4px 11px; font-weight: 500;"
        "}"
        "QToolButton#modeToggle:hover, QToolButton#utilToggle:hover, QToolButton#utilBtn:hover {"
        "  background-color: #eef2f7; border-color: #94a3b8; color: #0f172a;"
        "}"
        "QToolButton#modeToggle:checked {"
        "  background-color: #2563eb; color: #ffffff; border-color: #1d4ed8;"
        "}"
        "QToolButton#utilToggle:checked {"
        "  background-color: #eff6ff; color: #1d4ed8; border-color: #93c5fd;"
        "}"
        "QPushButton#catPill {"
        "  background-color: #f1f5f9; color: #475569; border: 1px solid transparent;"
        "  border-radius: 13px; padding: 4px 13px; font-size: 12px; font-weight: 500;"
        "}"
        "QPushButton#catPill:hover { background-color: #e2e8f0; color: #0f172a; }"
        "QPushButton#catPill:checked {"
        "  background-color: #2563eb; color: #ffffff; font-weight: 600;"
        "}"
        "QSplitter#mainSplitter::handle { background-color: transparent; }"
        "QWidget#sideCard, QWidget#tableCard {"
        "  background-color: #ffffff; border: 1px solid #e2e8f0; border-radius: 10px;"
        "}"
        "QLabel#cardHeader {"
        "  color: #64748b; font-weight: 600; font-size: 12px; padding: 2px 4px 4px 4px;"
        "}"
        "QListWidget#facetList {"
        "  background-color: transparent; color: #334155; border: none; outline: 0;"
        "}"
        "QListWidget#facetList::item { padding: 6px 10px; border-radius: 6px; margin: 1px 0px; }"
        "QListWidget#facetList::item:hover { background-color: #f1f5f9; color: #0f172a; }"
        "QListWidget#facetList::item:selected { background-color: #2563eb; color: #ffffff; }"
        "QTableView#resultTable {"
        "  background-color: #ffffff; alternate-background-color: #f9fbfd;"
        "  color: #0f172a; border: none; border-radius: 9px;"
        "  selection-background-color: #dbeafe; selection-color: #1e3a8a; outline: 0;"
        "}"
        "QTableView#resultTable::item { padding: 4px 8px; }"
        "QTableView#resultTable::item:hover { background-color: #f1f5f9; }"
        "QHeaderView::section {"
        "  background-color: #f8fafc; color: #475569; border: none;"
        "  border-bottom: 1px solid #e2e8f0; padding: 8px 10px; font-weight: 600; font-size: 12px;"
        "}"
        "QHeaderView::section:hover { background-color: #f1f5f9; color: #0f172a; }"
        "QWidget#previewHeader { border-bottom: 1px solid #edf2f7; }"
        "QLabel#previewTitle { color: #0f172a; font-weight: 600; font-size: 13px; }"
        "QLabel#previewMeta { color: #64748b; font-size: 11px; }"
        "QPushButton#actionPillPrimary {"
        "  background-color: #2563eb; color: #ffffff; border: none;"
        "  border-radius: 6px; padding: 5px 12px; font-size: 12px; font-weight: 500;"
        "}"
        "QPushButton#actionPillPrimary:hover { background-color: #1d4ed8; }"
        "QPushButton#actionPill {"
        "  background-color: #f1f5f9; color: #334155; border: 1px solid #e2e8f0;"
        "  border-radius: 6px; padding: 4px 10px; font-size: 12px;"
        "}"
        "QPushButton#actionPill:hover { background-color: #e2e8f0; color: #0f172a; }"
        "QPlainTextEdit#previewText {"
        "  background-color: #f8fafc; color: #1e293b; border: 1px solid #e2e8f0;"
        "  border-radius: 8px; padding: 8px;"
        "}"
        "QLabel#previewInfo, QLabel#previewImage {"
        "  color: #64748b; background-color: #f8fafc; border: 1px solid #e2e8f0; border-radius: 8px;"
        "}"
        "QStatusBar {"
        "  background-color: #ffffff; color: #64748b; border-top: 1px solid #e2e8f0;"
        "  min-height: 28px; padding: 2px 12px;"
        "}"
        "QLabel#statusLeft { color: #64748b; font-size: 12px; }"
        "QLabel#statusBadge {"
        "  background-color: #eff6ff; color: #1d4ed8; border: 1px solid #bfdbfe;"
        "  border-radius: 10px; padding: 2px 10px; font-size: 12px; font-weight: 500;"
        "}"
        "QScrollBar:vertical { background: transparent; width: 8px; margin: 2px; }"
        "QScrollBar::handle:vertical { background: #cbd5e1; border-radius: 4px; min-height: 28px; }"
        "QScrollBar::handle:vertical:hover { background: #94a3b8; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }"
        "QScrollBar:horizontal { background: transparent; height: 8px; margin: 2px; }"
        "QScrollBar::handle:horizontal { background: #cbd5e1; border-radius: 4px; min-width: 28px; }"
        "QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0px; }"));
  }
  if (view_) view_->viewport()->update();
}

void MainWindow::saveHistory(const QString& text) {
  if (text.trimmed().isEmpty()) return;
  QStringList list = historyModel_->stringList();
  list.removeAll(text);
  list.prepend(text);
  while (list.size() > 20) list.removeLast();
  historyModel_->setStringList(list);
  QSettings st;
  st.setValue("history", list);
}

void MainWindow::onReturnPressed() { saveHistory(searchEdit_->text()); }

// ---------------- 本地模式 ----------------

void MainWindow::tryLoadDbOrScan() {
  if (QFile::exists(opt_.dbPath) &&
      kysearch::FileIndex::load(opt_.dbPath.toStdString(), index_)) {
    // 校验快照根目录是否与本地设置一致，若用户在设置页增删了根目录则立即重扫
    QSettings st;
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    const auto skipEmpty = Qt::SkipEmptyParts;
#else
    const auto skipEmpty = QString::SkipEmptyParts;
#endif
    const QStringList cfgRoots = st.value("roots").toString().split(',', skipEmpty);
    bool match = true;
    if (!cfgRoots.isEmpty()) {
      auto norm = [](std::vector<std::string> v) {
        for (auto& s : v) {
          while (s.size() > 1 && s.back() == '/') s.pop_back();
          for (char& c : s)
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        return v;
      };
      std::vector<std::string> want;
      for (const QString& r : cfgRoots) want.push_back(r.trimmed().toStdString());
      match = (norm(index_.roots()) == norm(want));
    }
    if (match) {
      model_->setIndex(&index_);
      leftStatus_->setText(
          tr("● 索引就绪：%1 项（快照模式；启动 kysearchd 可获得实时索引）")
              .arg((qulonglong)index_.alive_count()));
      runSearch();
      return;
    }
    index_.clear();
  }
  startScan();
}

// 重建索引：本地模式串行收尾在途线程后清空重扫；远程模式转 RESCAN
void MainWindow::rebuildIndex() {
  if (opt_.remote) {
    if (sock_ && sock_->state() == QLocalSocket::ConnectedState) {
      sock_->write("RESCAN\n");
      leftStatus_->setText(tr("⟳ 已请求守护进程重建索引…"));
    } else {
      leftStatus_->setText(tr("✗ 守护进程未连接，无法重建索引"));
    }
    return;
  }
  ++searchGen_;  // 作废在途异步搜索
  if (searchThread_.joinable()) searchThread_.join();
  // 上一轮扫描若仍在跑必须先收尾：对 joinable 线程直接赋值会
  // std::terminate；且 scan 线程正在写 index_，clear() 会与之竞争
  if (scanThread_.joinable()) scanThread_.join();
  model_->setResults(std::vector<kysearch::u32>{});  // 旧下标对新索引无效
  index_.clear();
  startScan();
}

void MainWindow::startScan() {
  if (scanThread_.joinable()) scanThread_.join();  // 防重入（std::terminate）
  scanCancel_ = false;
  searchEdit_->setEnabled(false);
  leftStatus_->setText(tr("⟳ 正在建立索引…"));
  // 本地模式优先读取设置页配置的多根目录与排除目录，空则回退到 opt_.root
  std::vector<std::string> scanRoots;
  std::vector<std::string> scanExcludes;
  {
    QSettings st;
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    const auto skipEmpty = Qt::SkipEmptyParts;
#else
    const auto skipEmpty = QString::SkipEmptyParts;
#endif
    for (const QString& r : st.value("roots").toString().split(',', skipEmpty)) {
      const QString t = r.trimmed();
      if (!t.isEmpty()) scanRoots.push_back(t.toStdString());
    }
    for (const QString& x : st.value("exclude").toString().split(',', skipEmpty)) {
      const QString t = x.trimmed();
      if (!t.isEmpty()) scanExcludes.push_back(t.toStdString());
    }
  }
  if (scanRoots.empty()) {
    scanRoots.push_back(opt_.root.toStdString());
    if (opt_.root == QDir::homePath() && QDir(QStringLiteral("/media")).exists())
      scanRoots.push_back("/media");
  }
  scanThread_ = std::thread([this, scanRoots = std::move(scanRoots),
                             scanExcludes = std::move(scanExcludes)] {
    kysearch::ScanOptions sopt;
    sopt.roots = scanRoots;
    if (!scanExcludes.empty()) sopt.exclude_names = scanExcludes;
    sopt.pinyin_fn = kysearch::pinyin_key;
    sopt.cancel = &scanCancel_;  // 退出时尽快收尾，避免 join 挂住进程
    sopt.progress = [this](size_t f, size_t d) {
      if (shuttingDown_) return;
      QMetaObject::invokeMethod(this, "onScanProgress", Qt::QueuedConnection,
                                Q_ARG(qulonglong, (qulonglong)f),
                                Q_ARG(qulonglong, (qulonglong)d));
    };
    kysearch::Scanner sc(index_);
    sc.run(sopt);
    if (shuttingDown_) return;
    index_.save(opt_.dbPath.toStdString());
    QMetaObject::invokeMethod(this, "onScanFinished", Qt::QueuedConnection);
  });
}

void MainWindow::onScanProgress(qulonglong files, qulonglong dirs) {
  leftStatus_->setText(tr("⟳ 正在建立索引… 已索引 %1 个文件、%2 个目录")
                           .arg(files)
                           .arg(dirs));
}

void MainWindow::onScanFinished() {
  model_->setIndex(&index_);
  leftStatus_->setText(
      tr("● 索引就绪：%1 项（快照模式；启动 kysearchd 可获得实时索引）")
          .arg((qulonglong)index_.alive_count()));
  searchEdit_->setEnabled(true);
  searchEdit_->setFocus();
  runSearch();
}

void MainWindow::setQueryForTest(const QString& text) {
  searchEdit_->setText(text);
  runSearch();
}

void MainWindow::selectRowForTest(int row) {
  debounce_->stop();
  pendingSelectRow_ = row;  // 结果异步送达后应用
  if (model_ && row >= 0 && row < model_->rowCount()) {
    view_->selectRow(row);
    view_->setFocus();
    pendingSelectRow_ = -1;
  }
}

// 搜索框文本 + 侧栏类型过滤合成最终查询
QString MainWindow::effectiveQuery() const {
  QString t = searchEdit_->text().trimmed();
  if (!typeFilter_.isEmpty() && !t.contains(typeFilter_)) t += ' ' + typeFilter_;
  return t;
}

void MainWindow::onDebouncedSearch() {
  if (!searchEdit_->isEnabled()) return;
  runSearch();
}

void MainWindow::updateHighlightTerms() {
  if (!highlightDelegate_) return;
  QStringList terms;
  if (!regexBtn_->isChecked()) {
    const QString raw = searchEdit_->text();
    QStringList tokens;
    QString cur;
    for (const QChar ch : raw) {
      if (ch.isSpace()) {
        if (!cur.isEmpty()) { tokens.append(cur); cur.clear(); }
      } else {
        cur.append(ch);
      }
    }
    if (!cur.isEmpty()) tokens.append(cur);
    static const QStringList kSkipFilters = {
        QStringLiteral("ext:"), QStringLiteral("size:"),
        QStringLiteral("dm:"), QStringLiteral("type:"),
        QStringLiteral("content:")};
    static const QStringList kValueFilters = {
        QStringLiteral("file:"), QStringLiteral("folder:"),
        QStringLiteral("dir:"), QStringLiteral("path:")};
    for (QString tok : tokens) {
      if (tok.startsWith(QLatin1Char('!'))) continue;
      const QString low = tok.toLower();
      bool skip = false;
      for (const QString& pf : kSkipFilters) {
        if (low.startsWith(pf)) { skip = true; break; }
      }
      if (skip) continue;
      for (const QString& pf : kValueFilters) {
        if (low.startsWith(pf)) {
          tok = tok.mid(pf.size());
          break;
        }
      }
      for (QString part : tok.split(QLatin1Char('|'))) {
        part.remove(QLatin1Char('('));
        part.remove(QLatin1Char(')'));
        part.remove(QLatin1Char('*'));
        part.remove(QLatin1Char('?'));
        part.remove(QLatin1Char('"'));
        part.remove(QLatin1Char('\''));
        if (!part.isEmpty()) terms.append(part);
      }
    }
  }
  highlightDelegate_->setTerms(terms, pathBtn_->isChecked(),
                               caseBtn_->isChecked());
  if (view_) view_->viewport()->update();
}

void MainWindow::runSearch() {
  updateHighlightTerms();
  if (opt_.remote) {
    runRemoteSearch();
    return;
  }
  if (!searchEdit_->isEnabled() || !index_.finalized()) return;
  kysearch::QueryFlags flags;
  flags.match_path = pathBtn_->isChecked();
  flags.case_sensitive = caseBtn_->isChecked();
  flags.whole_word = wordBtn_->isChecked();
  flags.regex = regexBtn_->isChecked();
  const std::string text = effectiveQuery().toStdString();
  const QString qtext = QString::fromStdString(text);
  const std::string cdir =
      opt_.dbPath.section('/', 0, -2).toStdString() + "/content.db";
  const int gen = ++searchGen_;
  // 异步执行（百万条目时打字不卡 UI）；上一轮 worker 早已结束或毫秒级收尾
  if (searchThread_.joinable()) searchThread_.join();
  searchThread_ = std::thread([this, gen, flags, text, cdir, qtext] {
    auto q = kysearch::parse_query(text, flags);
    QElapsedTimer t;
    t.start();
    std::vector<kysearch::u32> res;
    index_.search(q, res);
#ifdef KYSEARCH_HAVE_SQLITE
    if (!q.content_terms.empty()) {
      kysearch::TextIndex ti;
      if (ti.open(cdir))
        kysearch::apply_content_filter(ti, q, index_, res);
      else
        res.clear();
    }
#endif
    const qint64 ms = t.elapsed();
    QMetaObject::invokeMethod(
        this,
        [this, gen, ms, qtext, res = std::move(res)]() mutable {
          if (gen != searchGen_.load()) return;  // 过期结果丢弃
          model_->setResults(std::move(res));
          if (sortCol_ >= 0) model_->applySort(sortCol_, sortOrder_);
          rightStatus_->setText(
              tr("命中 %1 · %2 ms").arg(model_->rowCount()).arg(ms));
          if (qEnvironmentVariableIsSet("KYSEARCH_GUI_DEBUG"))
            std::fprintf(stderr, "[gui] query='%s' hits=%d\n",
                         qtext.toUtf8().constData(), model_->rowCount());
          updateFacets();
          if (pendingSelectRow_ >= 0 && pendingSelectRow_ < model_->rowCount()) {
            view_->selectRow(pendingSelectRow_);
            view_->setFocus();
            pendingSelectRow_ = -1;
            if (qEnvironmentVariableIsSet("KYSEARCH_SEL_DEBUG"))
              std::fprintf(stderr, "[sel] applied, has=%d rows=%d\n",
                           (int)view_->selectionModel()->hasSelection(),
                           model_->rowCount());
          }
        },
        Qt::QueuedConnection);
  });
}

// ---------------- 远程模式（kysearchd）----------------

void MainWindow::runRemoteSearch() { sendRemoteSearch(0); }

void MainWindow::sendRemoteSearch(int offset) {
  if (!sock_ || sock_->state() != QLocalSocket::ConnectedState) return;
  QString f;
  if (pathBtn_->isChecked()) f += 'p';
  if (caseBtn_->isChecked()) f += 'c';
  if (wordBtn_->isChecked()) f += 'w';
  if (regexBtn_->isChecked()) f += 'r';
  const char* colName = "relevance";
  if (sortCol_ >= 0) {
    switch (sortCol_) {
      case ResultModel::ColPath: colName = "path"; break;
      case ResultModel::ColSize: colName = "size"; break;
      case ResultModel::ColMtime: colName = "mtime"; break;
      case ResultModel::ColType: colName = "type"; break;
      default: colName = "name"; break;
    }
  }
  const quint64 reqId = ++remoteReqId_;
  if (offset == 0) {
    remoteTotal_ = 0;
    remoteFirstPagePending_ = true;
    remoteLoadingMore_ = false;
  } else {
    remoteLoadingMore_ = true;
  }
  const QString cmd = QStringLiteral("SEARCH2\t%1\t%2\t%3\t%4\t%5\t%6\t%7\n")
                          .arg(reqId)
                          .arg(f.isEmpty() ? QStringLiteral("-") : f)
                          .arg(QLatin1String(colName))
                          .arg(sortOrder_ == Qt::AscendingOrder
                                   ? QStringLiteral("asc")
                                   : QStringLiteral("desc"))
                          .arg(offset)
                          .arg(remoteLimit_)
                          .arg(effectiveQuery());
  remoteRows_.clear();
  remoteTimer_.start();
  sock_->write(cmd.toUtf8());
}

void MainWindow::onRemoteConnected() {
  if (reconnectTimer_) reconnectTimer_->stop();
  if (pingTimer_) pingTimer_->start();
  sockBuf_.clear();
  remoteRows_.clear();
  remoteActiveReqId_ = 0;
  remoteLoadingMore_ = false;
  remoteFirstPagePending_ = false;
  sock_->write("STATUS\n");  // 拿后端/条目信息展示；后续查询独立解析
  runRemoteSearch();         // 重连或升级为守护进程模式后立即刷新结果
}

void MainWindow::onRemoteDisconnected() {
  if (pingTimer_) pingTimer_->stop();
  remoteLoadingMore_ = false;
  remoteFirstPagePending_ = false;
  remoteActiveReqId_ = 0;
  leftStatus_->setText(tr("✗ 守护进程已断开（自动重连中…）"));
  if (reconnectTimer_) reconnectTimer_->start();
}

void MainWindow::onRemoteReadyRead() {
  // 字节级累积 + 完整行再解码：按块解码会在 TCP 读边界切断多字节
  // UTF-8 字符（中文文件名变 U+FFFD 且不可恢复）；上限防服务端异常刷内存
  sockBuf_ += sock_->readAll();
  if (sockBuf_.size() > 64 * 1024 * 1024) {
    sockBuf_.clear();
    leftStatus_->setText(tr("✗ 守护进程响应异常（超限已丢弃）"));
    return;
  }
  int nl;
  while ((nl = sockBuf_.indexOf('\n')) >= 0) {
    QString line = QString::fromUtf8(sockBuf_.constData(), nl);
    sockBuf_.remove(0, nl + 1);
    if (line.endsWith('\r')) line.chop(1);

    if (line == QLatin1String("PONG") || line == QLatin1String("OK")) {
      continue;  // 保活 PONG 或 RESCAN OK
    }
    if (line.startsWith(QLatin1String("OK "))) {  // STATUS 或 SEARCH2 的 OK 行
      const QString rest = line.mid(3);
      if (rest.contains(QLatin1String("backend="))) {
        QHash<QString, QString> kv;
        for (const auto& p : rest.split(' ')) {
          auto e = p.split('=');
          if (e.size() == 2) kv[e[0]] = e[1];
        }
        leftStatus_->setText(
            tr("● 守护进程模式：%1 条目 · 监控 %2（实时索引）")
                .arg(kv.value("entries"))
                .arg(kv.value("backend")));
      } else {
        // SEARCH2: OK <req_id> <total>
        const int sp = rest.indexOf(' ');
        if (sp > 0) {
          bool ok1 = false, ok2 = false;
          const quint64 rid = rest.left(sp).toULongLong(&ok1);
          const qint64 tot = rest.mid(sp + 1).trimmed().toLongLong(&ok2);
          if (ok1 && ok2) {
            remoteActiveReqId_ = rid;
            if (rid == remoteReqId_) {
              remoteTotal_ = tot;
              remoteRows_.clear();
            }
          }
        }
      }
      continue;
    }
    if (line == QLatin1String("END") || line.startsWith(QLatin1String("END "))) {
      quint64 endRid = remoteActiveReqId_;
      if (line.size() > 4) {
        bool ok = false;
        const quint64 parsed = line.mid(4).trimmed().toULongLong(&ok);
        if (ok) endRid = parsed;
      }
      if (endRid != remoteReqId_) {
        remoteActiveReqId_ = 0;
        continue;  // 过期请求响应，丢弃
      }
      if (remoteLoadingMore_) {
        model_->appendRemoteResults(std::move(remoteRows_));
      } else {
        model_->setRemoteResults(std::move(remoteRows_));
      }
      remoteRows_.clear();
      remoteLoadingMore_ = false;
      remoteFirstPagePending_ = false;
      remoteActiveReqId_ = 0;
      const int shown = model_->rowCount();
      const qint64 elapsed = remoteTimer_.elapsed();
      if (remoteTotal_ > shown) {
        rightStatus_->setText(
            tr("命中 %1（显示前 %2）· %3 ms · 实时索引")
                .arg(remoteTotal_)
                .arg(shown)
                .arg(elapsed));
      } else {
        rightStatus_->setText(tr("命中 %1 · %2 ms · 实时索引")
                                  .arg(remoteTotal_)
                                  .arg(elapsed));
      }
      if (qEnvironmentVariableIsSet("KYSEARCH_GUI_DEBUG"))
        std::fprintf(stderr, "[gui] remote query='%s' hits=%lld shown=%d\n",
                     effectiveQuery().toUtf8().constData(),
                     (long long)remoteTotal_, shown);
      updateFacets();
      if (pendingSelectRow_ >= 0 && pendingSelectRow_ < model_->rowCount()) {
        view_->selectRow(pendingSelectRow_);
        view_->setFocus();
        pendingSelectRow_ = -1;
      }
      continue;
    }
    if (line.startsWith(QLatin1String("ERR"))) {
      rightStatus_->setText(line);
      remoteLoadingMore_ = false;
      remoteFirstPagePending_ = false;
      continue;
    }
    // 结果行：F|D<TAB>size<TAB>mtime_sec<TAB>path（仅在当前 req_id 匹配时累积）
    if (remoteActiveReqId_ != remoteReqId_) continue;
    const int t1 = line.indexOf('\t');
    const int t2 = t1 >= 0 ? line.indexOf('\t', t1 + 1) : -1;
    const int t3 = t2 >= 0 ? line.indexOf('\t', t2 + 1) : -1;
    if (t3 >= 0) {
      ResultModel::RemoteRow row;
      row.type = line.left(t1);
      // 保留原始字节数排序（原存格式化串"1.2 MB"导致 toLongLong 只取到 1）
      row.sizeBytes = line.mid(t1 + 1, t2 - t1 - 1).toLongLong();
      row.size = row.type == QLatin1String("D") ? QStringLiteral("-")
                                                : human_size_q(row.sizeBytes);
      row.mtime = QDateTime::fromSecsSinceEpoch(
                      line.mid(t2 + 1, t3 - t2 - 1).toLongLong())
                      .toString(QStringLiteral("yyyy-MM-dd hh:mm"));
      row.path = line.mid(t3 + 1);
      row.name = row.path.section('/', -1);
      remoteRows_.push_back(std::move(row));
    }
  }
}

// ---------------- 通用操作 ----------------

// 打开父目录并选中该文件（Everything /select 同款体验）。
// 走 freedesktop FileManager1.ShowItems（麒麟 peony 支持）；无该服务时退回普通打开目录。
void MainWindow::RevealInFileManager(const QString& path, bool& revealed) {
  revealed = false;
#ifdef KYSEARCH_HAVE_QTDBUS
  QDBusInterface fm(QStringLiteral("org.freedesktop.FileManager1"),
                    QStringLiteral("/org/freedesktop/FileManager1"),
                    QStringLiteral("org.freedesktop.FileManager1"));
  if (fm.isValid()) {
    QDBusReply<void> r = fm.call(
        QStringLiteral("ShowItems"),
        QStringList(QUrl::fromLocalFile(path).toString()),
        QStringLiteral(""));
    revealed = r.isValid();
  }
#endif
  if (!revealed)
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
}

void MainWindow::openSelected(bool openFolder) {
  auto rows = view_->selectionModel()->selectedRows(0);
  if (rows.isEmpty() && model_->rowCount() > 0)
    rows << model_->index(0, 0);
  for (const auto& idx : rows) {
    QString path = model_->rowPath(idx.row());
    if (openFolder) {
      bool revealed = false;
      RevealInFileManager(path, revealed);
    } else {
      QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    }
  }
}

void MainWindow::copyPaths() {
  QStringList paths;
  for (const auto& idx : view_->selectionModel()->selectedRows(0))
    paths << model_->rowPath(idx.row());
  if (!paths.isEmpty())
    QApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
}

void MainWindow::trashSelected() {
  auto rows = view_->selectionModel()->selectedRows(0);
  if (rows.isEmpty()) return;
  int done = 0;
  for (const auto& idx : rows) {
    QString path = model_->rowPath(idx.row());
    std::string err;
    if (kysearch::trash_move(path.toStdString(), &err)) {
      ++done;
      if (!opt_.remote) index_.remove_by_path(path.toStdString());
    } else {
      leftStatus_->setText(tr("删除失败：%1").arg(QString::fromStdString(err)));
    }
  }
  leftStatus_->setText(tr("已移入回收站 %1 项").arg(done));
  if (opt_.remote) {  // 守护进程监控自动同步，稍候刷新
    QTimer::singleShot(1200, this, [this] { runSearch(); });
  } else {
    runSearch();
  }
}

void MainWindow::updateFacets() {
  if (!facetsPanel_ || !facetsPanel_->isVisible()) return;
  const int n = model_->rowCount();
  facetList_->clear();
  if (n > 50000) {  // 超大结果集跳过聚合并提示
    facetList_->addItem(tr("结果超过 5 万项，已跳过聚合"));
    return;
  }
  QHash<QString, int> exts, dirs;
  int files = 0, dirs_cnt = 0;
  if (model_->remote()) {
    for (const auto& r : model_->remoteRows()) {
      if (r.type == "D") ++dirs_cnt;
      else ++files;
      QString name = r.name;
      int dot = name.lastIndexOf('.');
      if (dot >= 0 && dot + 1 < name.size())
        exts[name.mid(dot + 1).toLower()]++;
      dirs[r.path.section('/', 0, -2)]++;
    }
  } else {
    for (auto i : model_->localRows()) {
      const auto& e = index_.entry(i);
      if (e.type == kysearch::EntryType::Dir) ++dirs_cnt;
      else ++files;
      auto sv = index_.lname(i);
      QString nm = QString::fromUtf8(sv.data(), (int)sv.size());
      int dot = nm.lastIndexOf('.');
      if (dot >= 0 && dot + 1 < nm.size()) exts[nm.mid(dot + 1)]++;
      auto pv = index_.opath(i);
      QString fp = QString::fromUtf8(pv.data(), (int)pv.size());
      dirs[fp.section('/', 0, -2)]++;
    }
  }
  auto addSection = [this](const QString& title) {
    auto* h = new QListWidgetItem(title, facetList_);
    h->setFlags(Qt::NoItemFlags);
    facetList_->addItem(h);
  };
  auto addItems = [this](const QString& prefix, const QHash<QString, int>& m,
                         int top) {
    QVector<QPair<int, QString>> v;
    for (auto it = m.begin(); it != m.end(); ++it) v.append({it.value(), it.key()});
    std::sort(v.begin(), v.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (int i = 0; i < v.size() && i < top; ++i) {
      auto syntax = prefix == "ext:" ? "ext:" + v[i].second
                                     : "path:" + v[i].second;
      auto* it = new QListWidgetItem(
          tr("%1 × %2").arg(v[i].second).arg(v[i].first), facetList_);
      it->setData(Qt::UserRole, syntax);
      facetList_->addItem(it);
    }
  };
  addSection(tr("类型"));
  auto* fItem = new QListWidgetItem(tr("文件 × %1").arg(files), facetList_);
  fItem->setData(Qt::UserRole, "type:file");
  facetList_->addItem(fItem);
  auto* dItem = new QListWidgetItem(tr("文件夹 × %1").arg(dirs_cnt), facetList_);
  dItem->setData(Qt::UserRole, "type:dir");
  facetList_->addItem(dItem);
  addSection(tr("扩展名 Top 12"));
  addItems("ext:", exts, 12);
  addSection(tr("目录 Top 12"));
  addItems("path:", dirs, 12);
}

void MainWindow::applyFacet(const QString& syntax) {
  if (syntax.isEmpty()) return;
  QString text = searchEdit_->text();
  if (text.contains(syntax)) return;  // 已应用
  searchEdit_->setText(text.isEmpty() ? syntax : text + " " + syntax);
}

void MainWindow::startPreviewWorker() {
  previewThread_ = std::thread([this] {
    static const char* kText[] = {
        "txt", "md", "log", "csv", "json", "xml", "html", "htm", "ini", "conf",
        "yaml", "yml", "c", "h", "cpp", "hpp", "cc", "py", "java", "go", "rs",
        "js", "ts", "sh", "cmake", "sql", "vue", "css", "toml", "gradle",
        "properties"};
    static const char* kImg[] = {"png", "jpg", "jpeg", "bmp", "gif", "webp"};
    auto in_list = [](const QString& ext, const char* const* l, size_t n) {
      for (size_t i = 0; i < n; ++i)
        if (ext == QLatin1String(l[i])) return true;
      return false;
    };

    for (;;) {
      QString path;
      int gen = 0;
      {
        std::unique_lock<std::mutex> lk(previewMtx_);
        previewCv_.wait(lk, [this] { return previewStop_ || previewHasJob_; });
        if (previewStop_) break;
        path = previewJobPath_;
        gen = previewJobGen_;
        previewHasJob_ = false;
      }
      if (gen != previewGen_.load() || shuttingDown_) continue;

      const QFileInfo fi(path);
      const QString ext = fi.suffix().toLower();
      int kind = 0;  // 0=info, 1=text, 2=image
      QString textContent;
      QImage imageContent;

      if (in_list(ext, kText, sizeof kText / sizeof kText[0]) &&
          fi.size() <= 1024 * 1024) {
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) {
          const QByteArray data = f.read(256 * 1024);
          textContent = QString::fromUtf8(data);
          kind = 1;
        }
      } else if (in_list(ext, kImg, sizeof kImg / sizeof kImg[0])) {
        QImage img(path);
        if (!img.isNull()) {
          imageContent = img.scaled(360, 360, Qt::KeepAspectRatio,
                                    Qt::SmoothTransformation);
          kind = 2;
        }
      } else if (ext == QLatin1String("pdf")) {
        const QString pdftoppm =
            QStandardPaths::findExecutable(QStringLiteral("pdftoppm"));
        if (!pdftoppm.isEmpty()) {
          const QString prefix =
              QDir::tempPath() +
              QStringLiteral("/kysearch_pdf_%1_%2")
                  .arg(QCoreApplication::applicationPid())
                  .arg(gen);
          QProcess proc;
          proc.start(pdftoppm,
                     {QStringLiteral("-png"), QStringLiteral("-f"),
                      QStringLiteral("1"), QStringLiteral("-l"),
                      QStringLiteral("1"), QStringLiteral("-singlefile"),
                      QStringLiteral("-scale-to"), QStringLiteral("480"),
                      path, prefix});
          if (proc.waitForFinished(5000) && proc.exitCode() == 0) {
            const QString pngPath = prefix + QStringLiteral(".png");
            QImage img(pngPath);
            QFile::remove(pngPath);
            if (!img.isNull()) {
              imageContent = img.scaled(360, 480, Qt::KeepAspectRatio,
                                        Qt::SmoothTransformation);
              kind = 2;
            }
          } else {
            proc.kill();
            proc.waitForFinished(500);
            QFile::remove(prefix + QStringLiteral(".png"));
          }
        }
      }

      if (gen != previewGen_.load() || shuttingDown_) continue;

      QString infoText;
      if (kind == 0) {
        infoText = tr("%1\n%2\n大小：%3\n修改：%4\n\n（此类型无预览，双击打开）")
                       .arg(fi.fileName())
                       .arg(fi.absolutePath())
                       .arg(human_size_q(fi.size()))
                       .arg(fi.lastModified().toString(
                           QStringLiteral("yyyy-MM-dd hh:mm")));
      }
      QMetaObject::invokeMethod(
          this,
          [this, gen, kind, textContent, imageContent, infoText]() {
            if (gen != previewGen_.load() || shuttingDown_) return;
            if (kind == 1) {
              previewText_->setPlainText(textContent);
              previewStack_->setCurrentWidget(previewText_);
            } else if (kind == 2 && !imageContent.isNull()) {
              previewImage_->setPixmap(QPixmap::fromImage(imageContent));
              previewStack_->setCurrentWidget(previewImage_);
            } else {
              previewInfo_->setText(infoText);
              previewStack_->setCurrentWidget(previewInfo_);
            }
          },
          Qt::QueuedConnection);
    }
  });
}

void MainWindow::updatePreview() {
  if (!previewPanel_ || !previewPanel_->isVisible()) return;
  auto rows = view_->selectionModel()->selectedRows(0);
  if (rows.isEmpty()) {
    ++previewGen_;
    previewHeader_->setVisible(false);
    previewStack_->setCurrentWidget(previewInfo_);
    previewInfo_->setText(tr("选择一行查看预览"));
    return;
  }
  const int row = rows.first().row();
  const QString path = model_->rowPath(row);
  const QFileInfo fi(path);
  previewHeader_->setVisible(true);
  previewTitleLabel_->setText(fi.fileName().isEmpty() ? path : fi.fileName());
  const QString sizeStr = fi.isDir() ? tr("文件夹") : human_size_q(fi.size());
  previewMetaLabel_->setText(
      tr("%1 · %2").arg(sizeStr).arg(
          fi.lastModified().toString(QStringLiteral("yyyy-MM-dd hh:mm"))));
  const QIcon ic =
      model_->data(model_->index(row, ResultModel::ColName), Qt::DecorationRole)
          .value<QIcon>();
  previewIconLabel_->setPixmap(ic.pixmap(32, 32));

  const int gen = ++previewGen_;
  {
    std::lock_guard<std::mutex> lk(previewMtx_);
    previewJobPath_ = path;
    previewJobGen_ = gen;
    previewHasJob_ = true;
  }
  previewCv_.notify_one();
}

void MainWindow::exportCsv() {
  const int n = model_->rowCount();
  if (n == 0) return;
  QString out = QFileDialog::getSaveFileName(
      this, tr("导出 CSV"), QDir::homePath() + "/kysearch.csv", "CSV (*.csv)");
  if (out.isEmpty()) return;
  QFile f(out);
  if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
    leftStatus_->setText(tr("导出失败：%1").arg(out));
    return;
  }
  f.write("\"名称\",\"路径\",\"大小\",\"修改时间\",\"类型\"\n");
  QTextStream ts(&f);
  ts.setCodec("UTF-8");
  for (int r = 0; r < n; ++r) {
    QStringList cells;
    if (model_->remote()) {
      const auto& row = model_->remoteRows()[(size_t)r];
      cells << row.name << row.path.section('/', 0, -2) << row.size << row.mtime
            << (row.type == "D" ? tr("文件夹") : tr("文件"));
    } else {
      kysearch::u32 i = model_->localRows()[(size_t)r];
      const auto& e = index_.entry(i);
      QString p = model_->rowPath(r);
      cells << p.section('/', -1) << p.section('/', 0, -2)
            << human_size_q((qint64)e.size)
            << QDateTime::fromSecsSinceEpoch((qint64)e.mtime_sec)
                   .toString("yyyy-MM-dd hh:mm")
            << (e.type == kysearch::EntryType::Dir ? tr("文件夹")
                                                   : tr("文件"));
    }
    for (auto& c : cells) c.replace('"', "\"\"");
    ts << '\"' << cells.join("\",\"") << "\"\n";
  }
  leftStatus_->setText(tr("已导出 %1 行 -> %2").arg(n).arg(out));
}

void MainWindow::openSettings() {
  QDialog dlg(this);
  dlg.setWindowTitle(tr("设置"));
  auto* form = new QFormLayout(&dlg);
  // 根目录列表编辑器：添加（浏览）/移除，支持任意多个监控根
  auto* rootsList = new QListWidget(&dlg);
  rootsList->setSelectionMode(QAbstractItemView::SingleSelection);
  rootsList->setMaximumHeight(140);
  rootsList->setAlternatingRowColors(true);
  auto* addRootBtn = new QPushButton(tr("添加…"), &dlg);
  auto* delRootBtn = new QPushButton(tr("移除"), &dlg);
  delRootBtn->setEnabled(false);
  auto* rootsBtns = new QVBoxLayout();
  rootsBtns->addWidget(addRootBtn);
  rootsBtns->addWidget(delRootBtn);
  rootsBtns->addStretch(1);
  auto* rootsRow = new QWidget(&dlg);
  auto* rootsLay = new QHBoxLayout(rootsRow);
  rootsLay->setContentsMargins(0, 0, 0, 0);
  rootsLay->addWidget(rootsList, 1);
  rootsLay->addLayout(rootsBtns);
  auto* excludeEdit = new QLineEdit(&dlg);
  auto* contentEdit = new QLineEdit(&dlg);
  auto* autostartBox = new QCheckBox(tr("开机自动启动界面（托盘+热键）"), &dlg);
  auto* removableBox = new QCheckBox(tr("自动索引外接存储（U盘/移动硬盘）"), &dlg);
  QSettings st;
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
  const auto skipEmpty = Qt::SkipEmptyParts;
#else
  const auto skipEmpty = QString::SkipEmptyParts;  // focal/麒麟 Qt 5.12
#endif
  const QStringList savedRoots = st.value("roots").toString().split(',', skipEmpty);
  if (savedRoots.isEmpty()) {
    rootsList->addItem(QDir::homePath());
    if (QDir(QStringLiteral("/media")).exists())
      rootsList->addItem(QStringLiteral("/media"));
  } else {
    for (const QString& r : savedRoots) rootsList->addItem(r);
  }
  connect(addRootBtn, &QPushButton::clicked, this, [&] {
    const QString d = QFileDialog::getExistingDirectory(
        &dlg, tr("选择要索引的根目录"), QDir::homePath());
    if (d.isEmpty()) return;
    for (int i = 0; i < rootsList->count(); ++i)
      if (rootsList->item(i)->text() == d) return;  // 去重
    rootsList->addItem(d);
    rootsList->setCurrentRow(rootsList->count() - 1);
  });
  connect(rootsList, &QListWidget::itemSelectionChanged, this,
          [&] { delRootBtn->setEnabled(rootsList->currentRow() >= 0); });
  connect(delRootBtn, &QPushButton::clicked, this, [&] {
    const int row = rootsList->currentRow();
    if (row >= 0) delete rootsList->takeItem(row);
  });
  excludeEdit->setText(st.value("exclude").toString());
  contentEdit->setText(st.value("content_roots").toString());
  autostartBox->setChecked(QFile::exists(
      QDir::homePath() + "/.config/autostart/kysearch-gui.desktop"));
  removableBox->setChecked(st.value("auto_index_removable", false).toBool());
  form->addRow(tr("索引根目录（多个，全部实时监控）"), rootsRow);
  form->addRow(tr("排除目录名（逗号分隔）"), excludeEdit);
  form->addRow(tr("全文索引根（空=关闭）"), contentEdit);
  form->addRow("", autostartBox);
  form->addRow("", removableBox);
  auto* btns = new QDialogButtonBox(QDialogButtonBox::Save |
                                    QDialogButtonBox::Cancel, &dlg);
  form->addRow(btns);
  connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  auto* hint = new QLabel(
      tr("保存后生成 ~/.config/kysearch/kysearchd.conf；"
         "守护进程以 systemd 服务运行时自动重启生效，界面自动重连"), &dlg);
  hint->setWordWrap(true);
  form->addRow(hint);
  if (dlg.exec() != QDialog::Accepted) return;
  QStringList roots;
  for (int i = 0; i < rootsList->count(); ++i)
    roots << rootsList->item(i)->text();
  const QString rootsCsv = roots.join(',');
  st.setValue("roots", rootsCsv);
  st.setValue("exclude", excludeEdit->text());
  st.setValue("content_roots", contentEdit->text());
  st.setValue("auto_index_removable", removableBox->isChecked());
  // 写守护进程配置
  QDir().mkpath(QDir::homePath() + "/.config/kysearch");
  QFile cf(QDir::homePath() + "/.config/kysearch/kysearchd.conf");
  if (cf.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QTextStream ts(&cf);
    ts.setCodec("UTF-8");
    if (!rootsCsv.isEmpty()) ts << "roots=" << rootsCsv << "\n";
    if (!excludeEdit->text().isEmpty())
      ts << "exclude=" << excludeEdit->text() << "\n";
    if (!contentEdit->text().isEmpty())
      ts << "content-roots=" << contentEdit->text() << "\n";
    ts << "auto-index-removable="
       << (removableBox->isChecked() ? "true" : "false") << "\n";
  }
  // 开机自启（与托盘菜单共用同一实现）
  set_gui_autostart(autostartBox->isChecked());
  // 守护进程以 systemd 用户服务运行时自动重启，配置即时生效
  QProcess systemctl;
  systemctl.start(QStringLiteral("systemctl"),
                  {QStringLiteral("--user"), QStringLiteral("is-active"),
                   QStringLiteral("kysearch")});
  if (systemctl.waitForFinished(3000) && systemctl.exitCode() == 0) {
    QProcess::startDetached(QStringLiteral("systemctl"),
                            {QStringLiteral("--user"), QStringLiteral("restart"),
                             QStringLiteral("kysearch")});
    leftStatus_->setText(tr("✓ 设置已保存，守护进程重启中（界面将自动重连）"));
  } else if (!opt_.remote) {
    leftStatus_->setText(tr("✓ 设置已保存，正在按新根目录重建本地索引…"));
    rebuildIndex();
  } else {
    leftStatus_->setText(
        tr("✓ 设置已保存（手动运行的守护进程需重启后生效）"));
  }
}

void MainWindow::closeEvent(QCloseEvent* ev) {
  if (tray_ && !forceQuit_) {
    // 收进托盘不是退出：不能置 shuttingDown_（否则重开后扫描进度回调
    // /远程重连全部静默失效）
    hide();
    ev->ignore();  // 收进托盘，保持热键可用
    return;
  }
  shuttingDown_ = true;
  scanCancel_ = true;  // 取消在途扫描：join 前先让扫描尽快收尾
  if (scanThread_.joinable()) scanThread_.join();
  QMainWindow::closeEvent(ev);
}

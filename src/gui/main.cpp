// kysearch-gui 入口
// 常规：kysearch-gui [--db P] [--root P] [--theme 0|1|2]
// 远程：kysearch-gui --remote [--socket P]
// 单实例唤起（Wayland/UKUI 快捷键）：kysearch-gui --toggle
// 自动化截图：--query TEXT --screenshot out.png
#include <QApplication>
#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QScreen>
#include <QTimer>
#include <cstdio>
#include <cstring>

#include "gui/mainwindow.h"

#ifndef KYSEARCH_VERSION_STR
#define KYSEARCH_VERSION_STR "0.3.0"
#endif

namespace {

QString guiInstanceSocketPath() {
  const QString xdg = qEnvironmentVariable("XDG_RUNTIME_DIR");
  if (!xdg.isEmpty()) return xdg + QStringLiteral("/kysearch-gui.sock");
  const QString dir = QDir::homePath() + QStringLiteral("/.cache/kysearch");
  QDir().mkpath(dir);
  return dir + QStringLiteral("/gui.sock");
}

}  // namespace

int main(int argc, char** argv) {
  // --reveal 轻量路径：无显示环境也能用（QCoreApplication 即可）
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], "--reveal") == 0) {
      QCoreApplication app(argc, argv);
      bool revealed = false;
      MainWindow::RevealInFileManager(QString::fromLocal8Bit(argv[i + 1]), revealed);
      std::printf("revealed=%d\n", (int)revealed);
      return 0;
    }
  }
  QApplication app(argc, argv);
  QApplication::setApplicationName(QStringLiteral("kysearch"));
  QApplication::setApplicationVersion(QStringLiteral(KYSEARCH_VERSION_STR));
  QApplication::setQuitOnLastWindowClosed(true);

  QCommandLineParser p;
  p.setApplicationDescription(QStringLiteral("麒麟快搜 · KySearch"));
  p.addHelpOption();
  p.addVersionOption();
  QCommandLineOption dbOpt("db", "索引快照路径（默认 ~/.cache/kysearch/index.bin）", "path");
  QCommandLineOption rootOpt("root", "无快照时扫描的根目录（默认 $HOME）", "path");
  QCommandLineOption remoteOpt("remote", "强制连接 kysearchd 守护进程（实时索引）");
  QCommandLineOption localOpt("local", "强制本地快照模式，不连接守护进程");
  QCommandLineOption socketOpt("socket", "守护进程 socket 路径", "path");
  QCommandLineOption themeOpt("theme", "主题：0 跟随系统 1 浅色 2 深色", "n");
  QCommandLineOption queryOpt("query", "初始搜索词", "text");
  QCommandLineOption shotOpt("screenshot", "渲染后截图保存并退出（自动化测试）", "path");
  QCommandLineOption selOpt("select-row", "搜索后选中第 N 行（0 起，配合预览截图）", "n");
  QCommandLineOption revealOpt("reveal", "在文件管理器中打开所在文件夹并选中该文件", "path");
  QCommandLineOption toggleOpt("toggle", "切换已有搜索窗口的显示/隐藏（Wayland/UKUI 快捷键绑定用）");
  QCommandLineOption hiddenOpt("hidden", "启动时隐藏到托盘（升级热重启保持静默用）");
  p.addOptions({dbOpt, rootOpt, remoteOpt, localOpt, socketOpt, themeOpt,
                queryOpt, shotOpt, selOpt, revealOpt, toggleOpt, hiddenOpt});
  p.process(app);

  const QString guiSock = guiInstanceSocketPath();
  if (p.isSet(toggleOpt)) {
    QLocalSocket s;
    s.connectToServer(guiSock);
    if (s.waitForConnected(300)) {
      s.write("TOGGLE\n");
      s.waitForBytesWritten(300);
      s.disconnectFromServer();
      return 0;
    }
  } else if (p.value(shotOpt).isEmpty() && !p.isSet(hiddenOpt) &&
             p.value(queryOpt).isEmpty()) {
    // 常规重复启动：若已有实例运行，直接唤起原窗口并退出（防托盘重复图标）
    QLocalSocket s;
    s.connectToServer(guiSock);
    if (s.waitForConnected(200)) {
      s.write("SHOW\n");
      s.waitForBytesWritten(200);
      s.disconnectFromServer();
      return 0;
    }
  }

  MainWindow::Options mo;
  mo.dbPath = p.value(dbOpt);
  if (mo.dbPath.isEmpty()) {
    mo.dbPath = QDir::homePath() + QStringLiteral("/.cache/kysearch/index.bin");
    QDir().mkpath(QFileInfo(mo.dbPath).absolutePath());
  }
  mo.root = p.value(rootOpt).isEmpty() ? QDir::homePath() : p.value(rootOpt);
  const QString xdg = qEnvironmentVariable("XDG_RUNTIME_DIR");
  mo.socket = p.value(socketOpt).isEmpty()
                  ? (xdg.isEmpty()
                         ? QDir::homePath() +
                               QStringLiteral("/.cache/kysearch/daemon.sock")
                         : xdg + QStringLiteral("/kysearch.sock"))
                  : p.value(socketOpt);
  if (p.isSet(remoteOpt)) {
    mo.remote = true;
    mo.autoDetectDaemon = false;
  } else if (p.isSet(localOpt)) {
    mo.remote = false;
    mo.autoDetectDaemon = false;
  } else {
    // 默认自动探测守护进程：在线则自动连入实时模式，否则降级本地快照模式并在后台继续探测
    mo.autoDetectDaemon = true;
    QLocalSocket probe;
    probe.connectToServer(mo.socket);
    if (probe.waitForConnected(200)) {
      probe.disconnectFromServer();
      mo.remote = true;
    } else {
      mo.remote = false;
    }
  }
  mo.theme = p.value(themeOpt).isEmpty() ? 0 : p.value(themeOpt).toInt();
  mo.selectRow = p.value(selOpt).isEmpty() ? -1 : p.value(selOpt).toInt();

  MainWindow w(mo);

  // 单实例本地 socket（供 --toggle 唤起、SHOW 去重、postinst REEXEC 升级热重启）
  QLocalServer instanceServer;
  bool instanceListening = false;
  if (p.value(shotOpt).isEmpty()) {
    QLocalSocket probe;
    probe.connectToServer(guiSock);
    if (probe.waitForConnected(100)) {
      probe.disconnectFromServer();
    } else {
      QLocalServer::removeServer(guiSock);
      if (instanceServer.listen(guiSock)) {
        instanceListening = true;
        QObject::connect(
            &instanceServer, &QLocalServer::newConnection, &w,
            [&instanceServer, &instanceListening, &guiSock, &w] {
              while (QLocalSocket* c = instanceServer.nextPendingConnection()) {
                QObject::connect(
                    c, &QLocalSocket::readyRead, &w,
                    [c, &instanceServer, &instanceListening, &guiSock, &w] {
                      const QByteArray data = c->readAll();
                      if (data.contains("REEXEC")) {
                        const bool wasVisible = w.isVisible();
                        instanceServer.close();
                        QLocalServer::removeServer(guiSock);
                        instanceListening = false;
                        QStringList args = QCoreApplication::arguments().mid(1);
                        args.removeAll(QStringLiteral("--hidden"));
                        args.removeAll(QStringLiteral("--toggle"));
                        if (!wasVisible) args.append(QStringLiteral("--hidden"));
                        QProcess::startDetached(
                            QCoreApplication::applicationFilePath(), args);
                        w.requestForceQuit();
                      } else if (data.contains("QUIT")) {
                        w.requestForceQuit();
                      } else if (data.contains("SHOW")) {
                        w.showAndFocus();
                      } else if (data.contains("TOGGLE")) {
                        w.toggleVisibility();
                      }
                    });
                QObject::connect(c, &QLocalSocket::disconnected, c,
                                 &QLocalSocket::deleteLater);
              }
            });
      }
    }
  }

  if (!p.value(queryOpt).isEmpty()) w.setQueryForTest(p.value(queryOpt));
  if (!p.isSet(hiddenOpt)) w.show();
  if (mo.selectRow >= 0)
    w.selectRowForTest(mo.selectRow);  // 结果异步送达后应用选中

  // 自动化：打开指定对话框供截图（settings=设置页 / status=守护进程状态）
  const QString dlg = qEnvironmentVariable("KYSEARCH_GUI_DIALOG");
  if (!dlg.isEmpty())
    QTimer::singleShot(600, &w, [&w, dlg] {
      if (dlg == QLatin1String("settings")) w.openSettings();
      else if (dlg == QLatin1String("status")) w.showDaemonStatus();
    });

  if (!p.value(shotOpt).isEmpty()) {
    const QString out = p.value(shotOpt);
    QTimer::singleShot(900, &w, [&w, out, &app] {
      // 全屏抓取（Xvfb 下可含模态对话框）；无屏环境退回窗口抓取
      QPixmap pm;
      if (QScreen* sc = QApplication::primaryScreen()) pm = sc->grabWindow(0);
      if (pm.isNull()) pm = w.grab();
      pm.save(out);
      app.quit();
    });
  }
  const int rc = app.exec();
  if (instanceListening) {
    instanceServer.close();
    QLocalServer::removeServer(guiSock);
  }
  return rc;
}

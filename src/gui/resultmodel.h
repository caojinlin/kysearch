// 结果表模型 + 搜索关键词高亮代理
// 本地模式：只存 entry 下标（u32），百万行结果仅几 MB，QTableView 虚拟化渲染。
// 远程模式：守护进程返回的行数据（路径等字符串）。
#pragma once

#include <QAbstractTableModel>
#include <QFileIconProvider>
#include <QHash>
#include <QIcon>
#include <QString>
#include <QStringList>
#include <QStyledItemDelegate>
#include <vector>

#include "core/index.h"

class ResultModel : public QAbstractTableModel {
  Q_OBJECT
 public:
  enum Col { ColName = 0, ColPath, ColSize, ColMtime, ColType, ColCount };

  struct RemoteRow {
    QString type, name, path, size, mtime;
    qint64 sizeBytes = 0;  // 原始字节数（排序用；size 仅供显示）
  };

  explicit ResultModel(QObject* parent = nullptr);

  void setIndex(const kysearch::FileIndex* idx);
  void setResults(std::vector<kysearch::u32> rows);      // 本地模式
  void setRemoteResults(std::vector<RemoteRow> rows);    // 远程模式（替换）
  void appendRemoteResults(std::vector<RemoteRow> rows); // 远程模式（分页追加）
  bool remote() const { return remote_; }
  QString rowPath(int row) const;  // 两种模式统一的路径取值

  // 列排序（点击表头；本地/远程两种数据源各自比较器）
  void applySort(int col, Qt::SortOrder order);
  const std::vector<kysearch::u32>& localRows() const { return rows_; }
  const std::vector<RemoteRow>& remoteRows() const { return remote_rows_; }

  int rowCount(const QModelIndex& parent = {}) const override;
  int columnCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex& idx, int role) const override;
  QVariant headerData(int sec, Qt::Orientation o, int role) const override;
  Qt::ItemFlags flags(const QModelIndex& idx) const override;
  QStringList mimeTypes() const override;
  QMimeData* mimeData(const QModelIndexList& indexes) const override;

 private:
  QIcon iconForEntry(bool isDir, const QString& name) const;

  const kysearch::FileIndex* idx_ = nullptr;
  std::vector<kysearch::u32> rows_;
  std::vector<RemoteRow> remote_rows_;
  bool remote_ = false;
  QFileIconProvider iconProvider_;
  mutable QHash<QString, QIcon> iconCache_;
};

// 轻量关键词高亮代理（名称列，路径模式下含路径列）
class HighlightDelegate : public QStyledItemDelegate {
  Q_OBJECT
 public:
  explicit HighlightDelegate(QObject* parent = nullptr);

  void setTerms(const QStringList& terms, bool matchPath, bool caseSensitive);
  void setDarkTheme(bool dark) { dark_ = dark; }

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override;

 private:
  QStringList terms_;
  bool matchPath_ = false;
  bool caseSensitive_ = false;
  bool dark_ = false;
};

#include "gui/resultmodel.h"

#include <QApplication>
#include <QDateTime>
#include <QMimeData>
#include <QPainter>
#include <QSet>
#include <QStyle>
#include <QUrl>

#include <algorithm>
#include <cstdio>

namespace {

QString human_size(kysearch::u64 b) {
  char buf[32];
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  int u = 0;
  double v = (double)b;
  while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
  if (u == 0) std::snprintf(buf, sizeof buf, "%llu B", (unsigned long long)b);
  else std::snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
  return QString::fromUtf8(buf);
}

QString fromSv(std::string_view sv) {
  return QString::fromUtf8(sv.data(), (int)sv.size());
}

int textAdvance(const QFontMetrics& fm, const QString& s) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 11, 0)
  return fm.horizontalAdvance(s);
#else
  return fm.width(s);
#endif
}

QString themeIconForExt(const QString& ext) {
  if (ext == QLatin1String("pdf")) return QStringLiteral("application-pdf");
  if (ext == QLatin1String("doc") || ext == QLatin1String("docx") ||
      ext == QLatin1String("wps") || ext == QLatin1String("odt") ||
      ext == QLatin1String("rtf"))
    return QStringLiteral("x-office-document");
  if (ext == QLatin1String("xls") || ext == QLatin1String("xlsx") ||
      ext == QLatin1String("et") || ext == QLatin1String("ods") ||
      ext == QLatin1String("csv"))
    return QStringLiteral("x-office-spreadsheet");
  if (ext == QLatin1String("ppt") || ext == QLatin1String("pptx") ||
      ext == QLatin1String("dps") || ext == QLatin1String("odp"))
    return QStringLiteral("x-office-presentation");
  if (ext == QLatin1String("png") || ext == QLatin1String("jpg") ||
      ext == QLatin1String("jpeg") || ext == QLatin1String("gif") ||
      ext == QLatin1String("bmp") || ext == QLatin1String("webp") ||
      ext == QLatin1String("svg") || ext == QLatin1String("ico") ||
      ext == QLatin1String("tiff") || ext == QLatin1String("heic"))
    return QStringLiteral("image-x-generic");
  if (ext == QLatin1String("mp4") || ext == QLatin1String("mkv") ||
      ext == QLatin1String("avi") || ext == QLatin1String("mov") ||
      ext == QLatin1String("wmv") || ext == QLatin1String("flv") ||
      ext == QLatin1String("webm") || ext == QLatin1String("m4v"))
    return QStringLiteral("video-x-generic");
  if (ext == QLatin1String("mp3") || ext == QLatin1String("wav") ||
      ext == QLatin1String("flac") || ext == QLatin1String("aac") ||
      ext == QLatin1String("ogg") || ext == QLatin1String("m4a") ||
      ext == QLatin1String("wma") || ext == QLatin1String("ape"))
    return QStringLiteral("audio-x-generic");
  if (ext == QLatin1String("zip") || ext == QLatin1String("rar") ||
      ext == QLatin1String("7z") || ext == QLatin1String("tar") ||
      ext == QLatin1String("gz") || ext == QLatin1String("bz2") ||
      ext == QLatin1String("xz") || ext == QLatin1String("iso") ||
      ext == QLatin1String("deb"))
    return QStringLiteral("package-x-generic");
  if (ext == QLatin1String("txt") || ext == QLatin1String("md") ||
      ext == QLatin1String("log") || ext == QLatin1String("json") ||
      ext == QLatin1String("xml") || ext == QLatin1String("yaml") ||
      ext == QLatin1String("yml") || ext == QLatin1String("ini") ||
      ext == QLatin1String("conf") || ext == QLatin1String("toml") ||
      ext == QLatin1String("c") || ext == QLatin1String("h") ||
      ext == QLatin1String("cpp") || ext == QLatin1String("hpp") ||
      ext == QLatin1String("py") || ext == QLatin1String("java") ||
      ext == QLatin1String("go") || ext == QLatin1String("rs") ||
      ext == QLatin1String("js") || ext == QLatin1String("ts") ||
      ext == QLatin1String("sh") || ext == QLatin1String("sql") ||
      ext == QLatin1String("css") || ext == QLatin1String("html"))
    return QStringLiteral("text-x-generic");
  return {};
}

}  // namespace

ResultModel::ResultModel(QObject* parent) : QAbstractTableModel(parent) {}

QIcon ResultModel::iconForEntry(bool isDir, const QString& name) const {
  if (isDir) {
    const QString key = QStringLiteral("<dir>");
    auto it = iconCache_.constFind(key);
    if (it != iconCache_.constEnd()) return *it;
    QIcon ic = QIcon::fromTheme(QStringLiteral("folder"),
                                iconProvider_.icon(QFileIconProvider::Folder));
    iconCache_.insert(key, ic);
    return ic;
  }
  const int dot = name.lastIndexOf(QLatin1Char('.'));
  const QString ext = (dot > 0 && dot + 1 < name.size())
                          ? name.mid(dot + 1).toLower()
                          : QString();
  const QString key = ext.isEmpty() ? QStringLiteral("<file>") : ext;
  auto it = iconCache_.constFind(key);
  if (it != iconCache_.constEnd()) return *it;
  QIcon fallback = iconProvider_.icon(QFileIconProvider::File);
  const QString themeName = themeIconForExt(ext);
  QIcon ic = themeName.isEmpty() ? fallback
                                 : QIcon::fromTheme(themeName, fallback);
  iconCache_.insert(key, ic);
  return ic;
}

void ResultModel::setIndex(const kysearch::FileIndex* idx) {
  beginResetModel();
  idx_ = idx;
  remote_ = false;
  rows_.clear();
  endResetModel();
}

void ResultModel::setResults(std::vector<kysearch::u32> rows) {
  beginResetModel();
  remote_ = false;
  rows_ = std::move(rows);
  endResetModel();
}

void ResultModel::setRemoteResults(std::vector<RemoteRow> rows) {
  beginResetModel();
  remote_ = true;
  remote_rows_ = std::move(rows);
  endResetModel();
}

void ResultModel::appendRemoteResults(std::vector<RemoteRow> rows) {
  if (rows.empty()) return;
  const int first = (int)remote_rows_.size();
  const int last = first + (int)rows.size() - 1;
  beginInsertRows(QModelIndex(), first, last);
  remote_ = true;
  remote_rows_.reserve(remote_rows_.size() + rows.size());
  for (auto& r : rows) remote_rows_.push_back(std::move(r));
  endInsertRows();
}

QString ResultModel::rowPath(int row) const {
  // 统一边界校验：模型重置/空结果期间的历史调用不再越界
  if (remote_) {
    if (row < 0 || row >= (int)remote_rows_.size()) return {};
    return remote_rows_[(size_t)row].path;
  }
  if (!idx_ || row < 0 || row >= (int)rows_.size()) return {};
  return fromSv(idx_->opath(rows_[(size_t)row]));
}

void ResultModel::applySort(int col, Qt::SortOrder order) {
  bool asc = order == Qt::AscendingOrder;
  // 降序一律用「交换参数的同一个严格 less」实现：!r && name!= 的写法在
  // 键相等时双向返回 true，违反严格弱序，std::sort 行为未定义
  if (remote_) {
    auto key_less = [col](const RemoteRow& a, const RemoteRow& b) {
      switch (col) {
        case ColSize: return a.sizeBytes < b.sizeBytes;  // 字节数而非格式化串
        case ColMtime: return a.mtime < b.mtime;
        case ColType: return a.type < b.type;
        case ColPath: return a.path < b.path;
        default: return a.name < b.name;
      }
    };
    beginResetModel();
    std::sort(remote_rows_.begin(), remote_rows_.end(),
              [&key_less, asc](const RemoteRow& a, const RemoteRow& b) {
                return asc ? key_less(a, b) : key_less(b, a);
              });
    endResetModel();
    return;
  }
  if (!idx_) return;
  auto key_less = [this, col](kysearch::u32 a, kysearch::u32 b) {
    const kysearch::Entry& ea = idx_->entry(a);
    const kysearch::Entry& eb = idx_->entry(b);
    switch (col) {
      case ColSize: return ea.size < eb.size;
      case ColMtime: return ea.mtime_sec < eb.mtime_sec;
      case ColType: return ea.type < eb.type;
      case ColPath: return idx_->opath(a) < idx_->opath(b);
      default: return idx_->lname(a) < idx_->lname(b);
    }
  };
  beginResetModel();
  std::sort(rows_.begin(), rows_.end(),
            [&key_less, asc](kysearch::u32 a, kysearch::u32 b) {
              return asc ? key_less(a, b) : key_less(b, a);
            });
  endResetModel();
}

int ResultModel::rowCount(const QModelIndex& parent) const {
  return parent.isValid() ? 0
         : remote_ ? (int)remote_rows_.size() : (int)rows_.size();
}
int ResultModel::columnCount(const QModelIndex& parent) const {
  return parent.isValid() ? 0 : ColCount;
}

QVariant ResultModel::data(const QModelIndex& idx, int role) const {
  if (!idx.isValid() || idx.row() >= rowCount()) return {};
  const int c = idx.column();

  if (remote_) {
    const RemoteRow& r = remote_rows_[(size_t)idx.row()];
    if (role == Qt::DisplayRole) {
      switch (c) {
        case ColName: return r.name;
        case ColPath: return r.path.section('/', 0, -2);
        case ColSize: return r.type == "D" ? QStringLiteral("—") : r.size;
        case ColMtime: return r.mtime;
        case ColType: return r.type == "D" ? tr("文件夹") : tr("文件");
      }
    } else if (role == Qt::DecorationRole && c == ColName) {
      return iconForEntry(r.type == QLatin1String("D"), r.name);
    } else if (role == Qt::TextAlignmentRole &&
               (c == ColSize || c == ColMtime)) {
      return int(Qt::AlignRight | Qt::AlignVCenter);
    }
    return {};
  }

  if (!idx_) return {};
  const auto row = rows_[(size_t)idx.row()];
  const auto e = idx_->entry(row);

  if (role == Qt::DisplayRole) {
    switch (c) {
      case ColName: {
        auto op = idx_->opath(row);
        size_t p = op.find_last_of('/');
        return fromSv(p == std::string::npos ? std::string_view(op)
                                             : std::string_view(op).substr(p + 1));
      }
      case ColPath: {
        auto op = idx_->opath(row);
        size_t p = op.find_last_of('/');
        if (p == std::string::npos || p == 0)
          return fromSv(std::string_view(op).substr(0, 1));
        return fromSv(std::string_view(op).substr(0, p));
      }
      case ColSize:
        return e.type == kysearch::EntryType::Dir
                   ? QStringLiteral("—")
                   : human_size(e.size);
      case ColMtime:
        return QDateTime::fromSecsSinceEpoch((qint64)e.mtime_sec)
            .toString(QStringLiteral("yyyy-MM-dd hh:mm"));
      case ColType:
        return e.type == kysearch::EntryType::Dir ? tr("文件夹") : tr("文件");
    }
  } else if (role == Qt::DecorationRole && c == ColName) {
    auto op = idx_->opath(row);
    size_t p = op.find_last_of('/');
    QString nm = fromSv(p == std::string::npos ? std::string_view(op)
                                               : std::string_view(op).substr(p + 1));
    return iconForEntry(e.type == kysearch::EntryType::Dir, nm);
  } else if (role == Qt::TextAlignmentRole && (c == ColSize || c == ColMtime)) {
    return int(Qt::AlignRight | Qt::AlignVCenter);
  }
  return {};
}

QVariant ResultModel::headerData(int sec, Qt::Orientation o, int role) const {
  if (o != Qt::Horizontal || role != Qt::DisplayRole) return {};
  static const char* heads[] = {QT_TR_NOOP("名称"), QT_TR_NOOP("路径"),
                                QT_TR_NOOP("大小"), QT_TR_NOOP("修改时间"),
                                QT_TR_NOOP("类型")};
  if (sec < 0 || sec >= ColCount) return {};
  return tr(heads[sec]);
}

Qt::ItemFlags ResultModel::flags(const QModelIndex& idx) const {
  Qt::ItemFlags f = QAbstractTableModel::flags(idx);
  if (idx.isValid()) f |= Qt::ItemIsDragEnabled;
  return f;
}

QStringList ResultModel::mimeTypes() const {
  return {QStringLiteral("text/uri-list")};
}

QMimeData* ResultModel::mimeData(const QModelIndexList& indexes) const {
  auto* md = new QMimeData();
  QList<QUrl> urls;
  QSet<int> seenRows;
  for (const QModelIndex& idx : indexes) {
    if (!idx.isValid() || seenRows.contains(idx.row())) continue;
    seenRows.insert(idx.row());
    const QString path = rowPath(idx.row());
    if (!path.isEmpty()) urls.append(QUrl::fromLocalFile(path));
  }
  md->setUrls(urls);
  return md;
}

// ---------------- 关键词高亮代理 ----------------

HighlightDelegate::HighlightDelegate(QObject* parent)
    : QStyledItemDelegate(parent) {}

void HighlightDelegate::setTerms(const QStringList& terms, bool matchPath,
                                 bool caseSensitive) {
  terms_ = terms;
  matchPath_ = matchPath;
  caseSensitive_ = caseSensitive;
}

void HighlightDelegate::paint(QPainter* painter,
                              const QStyleOptionViewItem& option,
                              const QModelIndex& index) const {
  const int col = index.column();
  if (terms_.isEmpty() ||
      (col != ResultModel::ColName &&
       !(matchPath_ && col == ResultModel::ColPath))) {
    QStyledItemDelegate::paint(painter, option, index);
    return;
  }

  QStyleOptionViewItem opt = option;
  initStyleOption(&opt, index);
  const QString fullText = opt.text;
  if (fullText.isEmpty()) {
    QStyledItemDelegate::paint(painter, option, index);
    return;
  }

  const Qt::CaseSensitivity cs =
      caseSensitive_ ? Qt::CaseSensitive : Qt::CaseInsensitive;
  QVector<QPair<int, int>> spans;
  for (const QString& term : terms_) {
    if (term.isEmpty()) continue;
    int pos = 0;
    while ((pos = fullText.indexOf(term, pos, cs)) >= 0) {
      spans.append({pos, pos + term.size()});
      pos += term.size();
    }
  }
  if (spans.isEmpty()) {
    QStyledItemDelegate::paint(painter, option, index);
    return;
  }

  std::sort(spans.begin(), spans.end(),
            [](const QPair<int, int>& a, const QPair<int, int>& b) {
              return a.first < b.first ||
                     (a.first == b.first && a.second < b.second);
            });
  QVector<QPair<int, int>> merged;
  for (const auto& s : spans) {
    if (merged.isEmpty() || s.first > merged.back().second)
      merged.append(s);
    else if (s.second > merged.back().second)
      merged.back().second = s.second;
  }

  const QStyle* style =
      opt.widget ? opt.widget->style() : QApplication::style();
  opt.text.clear();
  style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);

  QRect textRect =
      style->subElementRect(QStyle::SE_ItemViewItemText, &opt, opt.widget);
  const int margin =
      style->pixelMetric(QStyle::PM_FocusFrameHMargin, &opt, opt.widget) + 2;
  textRect.adjust(margin, 0, -margin, 0);
  if (textRect.width() <= 0) return;

  const QString display =
      opt.fontMetrics.elidedText(fullText, opt.textElideMode, textRect.width());
  const int maxLen = display.size();

  const bool selected = (opt.state & QStyle::State_Selected) != 0;
  const QColor normalFg =
      opt.palette.color(selected ? QPalette::HighlightedText : QPalette::Text);
  const QColor hlBg = selected
                          ? (dark_ ? QColor(255, 255, 255, 64)
                                   : QColor(37, 99, 235, 52))
                          : (dark_ ? QColor(59, 130, 246, 95)
                                   : QColor(254, 240, 138, 220));
  const QColor hlFg = selected
                          ? opt.palette.color(QPalette::HighlightedText)
                          : (dark_ ? QColor(147, 197, 253)
                                   : QColor(30, 58, 138));

  QFont boldFont = opt.font;
  boldFont.setBold(true);
  const QFontMetrics normalFm(opt.font);
  const QFontMetrics boldFm(boldFont);

  painter->save();
  painter->setClipRect(textRect);
  const int baseline =
      textRect.top() + (textRect.height() + normalFm.ascent() - normalFm.descent()) / 2;
  int x = textRect.left();
  int cursor = 0;

  auto drawSeg = [&](const QString& seg, bool hl) {
    if (seg.isEmpty() || x >= textRect.right()) return;
    const QFontMetrics& fm = hl ? boldFm : normalFm;
    const int w = textAdvance(fm, seg);
    if (hl) {
      QRect bgRect(x - 2, textRect.top() + 6, w + 4, textRect.height() - 12);
      painter->setPen(Qt::NoPen);
      painter->setBrush(hlBg);
      painter->drawRoundedRect(bgRect, 4, 4);
      painter->setFont(boldFont);
      painter->setPen(hlFg);
    } else {
      painter->setFont(opt.font);
      painter->setPen(normalFg);
    }
    painter->drawText(x, baseline, seg);
    x += w;
  };

  for (const auto& sp : merged) {
    const int s0 = std::min(sp.first, maxLen);
    const int s1 = std::min(sp.second, maxLen);
    if (s0 > cursor) drawSeg(display.mid(cursor, s0 - cursor), false);
    if (s1 > s0) drawSeg(display.mid(s0, s1 - s0), true);
    cursor = std::max(cursor, s1);
    if (cursor >= maxLen) break;
  }
  if (cursor < maxLen) drawSeg(display.mid(cursor), false);
  painter->restore();
}

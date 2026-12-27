// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
#include "appimagesortfiltermodel.h"
#include "appimagelistmodel.h"


AppImageSortFilterModel::AppImageSortFilterModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
    setDynamicSortFilter(true);
    sort(0, Qt::AscendingOrder);
}

void AppImageSortFilterModel::setFilterText(const QString &text)
{
    if (m_filterText == text)
        return;
    beginFilterChange();
    m_filterText = text;
    endFilterChange(Direction::Rows);
    Q_EMIT filterTextChanged();
}

void AppImageSortFilterModel::setSortField(int field)
{
    if (m_sortField == field)
        return;
    m_sortField = field;
    Q_EMIT sortFieldChanged();
    invalidate();
}

void AppImageSortFilterModel::setStatusFilter(int state)
{
    if (m_statusFilter == state)
        return;
    beginFilterChange();
    m_statusFilter = state;
    endFilterChange(Direction::Rows);
    Q_EMIT statusFilterChanged();
}

bool AppImageSortFilterModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
{
    if (m_statusFilter >= 0) {
        auto *list = qobject_cast<AppImageListModel *>(sourceModel());
        const bool match = list && (m_statusFilter == int(UpdateState::UpdateAvailable)
                                        ? list->hasPendingUpdate(sourceRow)
                                        : list->updateStateForRow(sourceRow) == m_statusFilter
                                              && !list->hasPendingUpdate(sourceRow));
        if (!match)
            return false;
    }
    if (m_filterText.isEmpty())
        return true;
    const QAbstractItemModel *src = sourceModel();
    const QModelIndex idx = src->index(sourceRow, 0, sourceParent);
    const QString cleanName = src->data(idx, AppImageListModel::CleanNameRole).toString();
    const QString appName   = src->data(idx, AppImageListModel::AppNameRole).toString();
    return cleanName.contains(m_filterText, Qt::CaseInsensitive)
        || appName.contains(m_filterText, Qt::CaseInsensitive);
}

bool AppImageSortFilterModel::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (!src)
        return false;

    const int lrow = left.row();
    const int rrow = right.row();

    // Updates first under every sort (their own "Updates available" section); by status the
    // whole order is the update state.
    const int lrank = src->statusRank(lrow);
    const int rrank = src->statusRank(rrow);
    if (m_sortField == SortByStatus) {
        if (lrank != rrank)
            return lrank < rrank;
    } else if ((lrank == 0) != (rrank == 0)) {
        return lrank == 0;
    }

    // Skip the role dispatch in data() — pull primary keys directly off the Item.
    if (m_sortField != SortByName && m_sortField != SortByStatus) {
        const QVariant a = src->sortKey(lrow, m_sortField);
        const QVariant b = src->sortKey(rrow, m_sortField);
        switch (m_sortField) {
        case SortBySize: {
            const qint64 aa = a.toLongLong();
            const qint64 bb = b.toLongLong();
            if (aa != bb) return aa > bb; // largest first
            break;
        }
        case SortByCategory: {
            const int cmp = a.toString().compare(b.toString(), Qt::CaseInsensitive);
            if (cmp != 0) return cmp < 0;
            break;
        }
        case SortByDate: {
            const QDateTime aa = a.toDateTime();
            const QDateTime bb = b.toDateTime();
            if (aa != bb) return aa > bb; // newest first
            break;
        }
        default:
            break;
        }
    }

    return src->displayNameForRow(lrow)
              .compare(src->displayNameForRow(rrow), Qt::CaseInsensitive) < 0;
}

int AppImageSortFilterModel::rowForPath(const QString &path) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    const int sourceRow = src ? src->rowForPath(path) : -1;
    if (sourceRow < 0)
        return -1;
    const QModelIndex proxy = mapFromSource(src->index(sourceRow, 0));
    return proxy.isValid() ? proxy.row() : -1;
}

int AppImageSortFilterModel::sourceRowFor(int proxyRow) const
{
    return mapToSource(index(proxyRow, 0)).row();
}

void AppImageSortFilterModel::toggleDesktopLink(int proxyRow, bool enable)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (src)
        src->toggleDesktopLink(sourceRowFor(proxyRow), enable);
}

void AppImageSortFilterModel::requestRemoveAt(int proxyRow)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (src)
        src->requestRemoveAt(sourceRowFor(proxyRow));
}

void AppImageSortFilterModel::requestLaunch(int proxyRow)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (src)
        src->requestLaunch(sourceRowFor(proxyRow));
}

void AppImageSortFilterModel::downloadUpdate(int proxyRow)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (src)
        src->downloadUpdate(sourceRowFor(proxyRow));
}

QVariantMap AppImageSortFilterModel::itemData(int proxyRow) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (!src) return {};
    return src->itemData(sourceRowFor(proxyRow));
}

QVariantMap AppImageSortFilterModel::updateSource(int proxyRow) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    if (!src) return {};
    return src->updateSource(sourceRowFor(proxyRow));
}

bool AppImageSortFilterModel::setUpdateSource(int proxyRow, const QString &input, const QString &type, bool prerelease,
                                         const QVariantMap &options)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    return src && src->setUpdateSource(sourceRowFor(proxyRow), input, type, prerelease, options);
}

QString AppImageSortFilterModel::environment(int proxyRow) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    return src ? src->environment(sourceRowFor(proxyRow)) : QString();
}

QVariantList AppImageSortFilterModel::setEnvironment(int proxyRow, const QString &text)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    return src ? src->setEnvironment(sourceRowFor(proxyRow), text) : QVariantList();
}

QVariantMap AppImageSortFilterModel::configFolder(int proxyRow) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    return src ? src->configFolder(sourceRowFor(proxyRow)) : QVariantMap();
}

void AppImageSortFilterModel::setConfigFolder(int proxyRow, bool enable, const QStringList &moveDirs)
{
    if (auto *src = qobject_cast<AppImageListModel *>(sourceModel()))
        src->setConfigFolder(sourceRowFor(proxyRow), enable, moveDirs);
}

bool AppImageSortFilterModel::restorePrevious(int proxyRow)
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    return src && src->restorePrevious(sourceRowFor(proxyRow));
}

QVariantMap AppImageSortFilterModel::sandbox(int proxyRow) const
{
    auto *src = qobject_cast<AppImageListModel *>(sourceModel());
    return src ? src->sandbox(sourceRowFor(proxyRow)) : QVariantMap();
}

void AppImageSortFilterModel::setSandbox(int proxyRow, bool enabled, const QStringList &folders, bool network)
{
    if (auto *src = qobject_cast<AppImageListModel *>(sourceModel()))
        src->setSandbox(sourceRowFor(proxyRow), enabled, folders, network);
}

void AppImageSortFilterModel::setPinned(int proxyRow, bool pinned)
{
    if (auto *src = qobject_cast<AppImageListModel *>(sourceModel()))
        src->setPinned(sourceRowFor(proxyRow), pinned);
}

void AppImageSortFilterModel::checkSignature(int proxyRow)
{
    if (auto *src = qobject_cast<AppImageListModel *>(sourceModel()))
        src->checkSignature(sourceRowFor(proxyRow));
}

void AppImageSortFilterModel::fetchReleaseNotes(int proxyRow)
{
    if (auto *src = qobject_cast<AppImageListModel *>(sourceModel()))
        src->fetchReleaseNotes(sourceRowFor(proxyRow));
}

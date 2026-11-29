/*
 * columnwidths.cpp - a list's columns each resizable by hand
 *                    (columnwidths.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "columnwidths.h"

#include <QAbstractItemView>
#include <QCoreApplication>
#include <QEvent>
#include <QHeaderView>
#include <QMenu>
#include <QPointer>
#include <QTimer>
#include <QTreeView>

#include <algorithm>

namespace qucs_s {

namespace {

// Lays the columns out as Stretch and ResizeToContents did, until one is
// dragged (a child of the header, found by its name).
class ColumnFitter : public QObject {
public:
    ColumnFitter(QAbstractItemView* view, QHeaderView* header, int fill) : QObject(header), a_view(view), a_header(header), a_fill(fill)
    {
        setObjectName(QStringLiteral("columnFitter"));
        header->setSectionResizeMode(QHeaderView::Interactive);
        header->setStretchLastSection(false);
        header->setSectionsMovable(false);
        // (Resized or shown; its font or style changed - and the header's -,
        // its contents' widths with them, as ResizeToContents followed them.)
        view->viewport()->installEventFilter(this);
        view->installEventFilter(this);
        header->installEventFilter(this);
        connect(header, &QHeaderView::sectionResized, this, [this] {
            if (!a_fitting) a_dragged = true;
        });
        connect(header, &QHeaderView::sectionCountChanged, this, &ColumnFitter::later);
        if (QAbstractItemModel* model = view->model()) {
            connect(model, &QAbstractItemModel::rowsInserted, this, &ColumnFitter::later);
            connect(model, &QAbstractItemModel::rowsRemoved, this, &ColumnFitter::later);
            connect(model, &QAbstractItemModel::modelReset, this, &ColumnFitter::later);
            connect(model, &QAbstractItemModel::layoutChanged, this, &ColumnFitter::later);
            connect(model, &QAbstractItemModel::dataChanged, this, &ColumnFitter::later);
            connect(model, &QAbstractItemModel::headerDataChanged, this, &ColumnFitter::later);
        }
        // (A tree's rows opened or closed change what is in sight.)
        if (auto* tree = qobject_cast<QTreeView*>(view)) {
            connect(tree, &QTreeView::expanded, this, &ColumnFitter::later);
            connect(tree, &QTreeView::collapsed, this, &ColumnFitter::later);
        }
        header->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(header, &QHeaderView::customContextMenuRequested, this, [this](QPoint at) {
            QMenu menu(a_header);
            menu.addAction(QCoreApplication::translate("ColumnWidths", "Fit the Columns"), this, [this] {
                a_dragged = false;
                fit();
            });
            menu.exec(a_header->viewport()->mapToGlobal(at));
        });
        later();
    }

    bool dragged() const { return a_dragged; }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        switch (event->type()) {
        case QEvent::Resize:
        case QEvent::Show:
        case QEvent::FontChange:
        case QEvent::StyleChange:
        case QEvent::ApplicationFontChange: later(); break;
        default: break;
        }
        return QObject::eventFilter(watched, event);
    }

private:
    void later()
    {
        if (a_dragged || a_pending) return;
        a_pending = true;
        QTimer::singleShot(0, this, [this] { fit(); });
    }

    void fit()
    {
        a_pending = false;
        if (a_dragged || !a_view || a_header->count() == 0) return;
        a_fitting = true;
        int used = 0;
        for (int c = 0; c < a_header->count(); ++c) {
            if (c == a_fill || a_header->isSectionHidden(c)) continue;
            const int w = std::max(a_view->sizeHintForColumn(c), a_header->sectionSizeHint(c));
            a_header->resizeSection(c, w);
            used += w;
        }
        if (a_fill >= 0 && a_fill < a_header->count() && !a_header->isSectionHidden(a_fill))
            a_header->resizeSection(a_fill, std::max(a_header->sectionSizeHint(a_fill), a_view->viewport()->width() - used));
        a_fitting = false;
    }

    QPointer<QAbstractItemView> a_view;
    QHeaderView* a_header;
    int a_fill;
    bool a_dragged = false;   // a column was dragged: left as it is
    bool a_fitting = false;   // (its own resizing, not a drag)
    bool a_pending = false;
};

} // namespace

void makeColumnsResizable(QAbstractItemView* view, QHeaderView* header, int fill)
{
    if (view == nullptr || header == nullptr || header->findChild<QObject*>(QStringLiteral("columnFitter"), Qt::FindDirectChildrenOnly)) return;
    new ColumnFitter(view, header, fill);
}

bool columnsDragged(const QHeaderView* header)
{
    const auto* fitter =
        header != nullptr ? dynamic_cast<const ColumnFitter*>(header->findChild<QObject*>(QStringLiteral("columnFitter"), Qt::FindDirectChildrenOnly)) : nullptr;
    return fitter != nullptr && fitter->dragged();
}

} // namespace qucs_s

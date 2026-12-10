/*
 * rf25panel.cpp - the RF 2.5D panel: the model's tree and the settings of
 *                 the node chosen
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "rf25panel.h"

#include "main.h"
#include "misc.h"
#include "multiphysicspanel.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSet>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

using namespace qucs_s::rf25;
using qucs_s::fem::PropertyDef;

namespace {

constexpr int TagRole = Qt::UserRole + 1;

/// A node's icon: the one drawer of them (multiphysicspanel.cpp), which
/// has this tree's glyph names too.
QIcon glyph(const QString& icon)
{
    return MultiphysicsPanel::nodeGlyph(icon);
}

/// A table cell as text, whatever JSON holds it.
QString cellText(const QJsonValue& v)
{
    if (v.isDouble()) return qucs_s::fem::formatNumber(v.toDouble(), 15);
    if (v.isBool()) return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    return v.toString();
}

} // namespace

// ------------------------------------------------------------------ The panel

RF25Panel::RF25Panel(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("RF25Panel"));
    auto* all = new QVBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    a_pages = new QStackedWidget(this);
    all->addWidget(a_pages);

    // No model in front: make one, open one.
    a_start = new QWidget(a_pages);
    {
        auto* v = new QVBoxLayout(a_start);
        v->setContentsMargins(10, 10, 10, 10);
        v->addWidget(new QLabel(tr("<b>RF 2.5D</b>"), a_start));
        auto* about = new QLabel(tr("A planar structure solved as a stack and a layout: the layers in z - the substrate, "
                                    "the dielectrics, the metals, the vias between them, the ground and the cover -, the "
                                    "shapes in x and y from a GDSII or OASIS file with a map that says which layer of the "
                                    "file is which layer of the stack, ports on the metals, a mesh and a frequency sweep. "
                                    "This build holds the model, its stack and its layout; the solver comes after it. "
                                    "Open a model (.qrf25) to see its tree here."),
                                 a_start);
        about->setWordWrap(true);
        // (Wrapped to the dock's width: its length is not to widen the dock -
        // and narrow the window's documents - nor to make it taller.)
        about->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        about->setMinimumHeight(0);
        v->addWidget(about);
        a_newButton = new QPushButton(tr("New Model"), a_start);
        a_newButton->setObjectName(QStringLiteral("rfNewModel"));
        connect(a_newButton, &QPushButton::clicked, this, &RF25Panel::newModelRequested);
        auto* open = new QPushButton(tr("Open Model…"), a_start);
        open->setObjectName(QStringLiteral("rfOpenModel"));
        connect(open, &QPushButton::clicked, this, [this] { emit openModelRequested(QString()); });
        auto* buttons = new QHBoxLayout;
        buttons->addWidget(a_newButton);
        buttons->addWidget(open);
        buttons->addStretch(1);
        v->addLayout(buttons);
        v->addWidget(new QLabel(tr("Recent models"), a_start));
        a_recent = new QListWidget(a_start);
        a_recent->setObjectName(QStringLiteral("rfRecent"));
        v->addWidget(a_recent, 1);
        connect(a_recent, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
            emit openModelRequested(item->data(Qt::UserRole).toString());
        });
    }
    a_pages->addWidget(a_start);

    a_splitter = new QSplitter(Qt::Vertical, a_pages);
    a_splitter->setObjectName(QStringLiteral("rfPanelSplitter"));
    a_tree = new QTreeWidget(a_splitter);
    a_tree->setObjectName(QStringLiteral("rfTree"));
    a_tree->setColumnCount(2);
    // Hidden, but named: a reader of the window (get_ui) was given Qt's
    // own "1" and "2" for them.
    a_tree->setHeaderLabels({tr("Node"), tr("Status")});
    a_tree->setHeaderHidden(true);
    a_tree->header()->setStretchLastSection(false);
    a_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    a_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    a_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    a_tree->setEditTriggers(QAbstractItemView::EditKeyPressed | QAbstractItemView::SelectedClicked);
    a_tree->installEventFilter(this);
    connect(a_tree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
        if (a_rebuilding || item == nullptr || !a_doc) return;
        a_doc->focusNode(item->data(0, TagRole).toString());
        showSettings();
    });
    connect(a_tree, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QTreeWidgetItem* item = a_tree->itemAt(pos);
        if (item == nullptr) return;
        a_tree->setCurrentItem(item);
        if (QMenu* menu = menuFor(item->data(0, TagRole).toString())) {
            menu->exec(a_tree->viewport()->mapToGlobal(pos));
            menu->deleteLater();
        }
    });
    connect(a_tree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem* item, int column) {
        if (a_rebuilding || column != 0 || !a_doc) return;
        const QString tag = item->data(0, TagRole).toString();
        const Node* n = a_doc->model().find(tag);
        const NodeKind* k = n != nullptr ? kindOf(*n) : nullptr;
        // A part of the tree itself is not renamed: the root's row is the
        // model's file name, written there whenever the tree is filled, and
        // a rename would have put that name into the model.
        if (k != nullptr && k->fixed) return;
        if (n != nullptr && item->text(0) != nameOf(*n)) renameNode(tag, item->text(0));
    });
    a_scroll = new QScrollArea(a_splitter);
    a_scroll->setWidgetResizable(true);
    a_scroll->setFrameShape(QFrame::NoFrame);
    a_form = new QWidget;
    a_form->setObjectName(QStringLiteral("rfSettings"));
    a_scroll->setWidget(a_form);
    a_splitter->addWidget(a_tree);
    a_splitter->addWidget(a_scroll);
    a_splitter->setStretchFactor(0, 1);
    a_splitter->setStretchFactor(1, 1);
    a_splitter->setSizes({500, 420});
    a_pages->addWidget(a_splitter);
    fillStart();
    a_pages->setCurrentWidget(a_start);
}

void RF25Panel::fillStart()
{
    a_recent->clear();
    for (const QString& r : QucsSettings.RecentDocs)
        if (r.endsWith(QLatin1String(".qrf25"), Qt::CaseInsensitive) && QFileInfo::exists(r)) {
            auto* item = new QListWidgetItem(glyph(QStringLiteral("model")), QFileInfo(r).fileName(), a_recent);
            item->setData(Qt::UserRole, r);
            item->setToolTip(r);
        }
}

void RF25Panel::setDocument(RF25Doc* doc)
{
    if (a_doc == doc) return;
    for (const QMetaObject::Connection& c : a_connections) disconnect(c);
    a_connections.clear();
    a_doc = doc;
    if (doc == nullptr) {
        fillStart();
        a_pages->setCurrentWidget(a_start);
        return;
    }
    a_connections << connect(doc, &RF25Doc::modelChanged, this, [this] {
        rebuildTree();
        // A read - the file opened, or read again because it changed on
        // disk - comes from no field of the form, so the form is made
        // again now. Deferred, a tool call that read the file first was
        // answered with the form of the file before: the first get_ui
        // after a file was mended still listed what it had mended. An edit stays deferred: it comes
        // from one of the form's own fields, which must not be destroyed
        // in its own signal.
        if (a_doc && a_doc->lastChangeWasRead()) {
            a_settingsPending = false;
            showSettings();
        } else {
            scheduleSettings();
        }
    });
    a_connections << connect(doc, &RF25Doc::stateChanged, this, [this] {
        updateStatusColumn();
        scheduleSettings();
    });
    // The shapes and the mesh made again: what the Processing, the Mesh
    // and the Layout say they did is of that run.
    a_connections << connect(doc, &RF25Doc::preparedChanged, this, [this] { scheduleSettings(); });
    a_connections << connect(doc, &RF25Doc::solvedChanged, this, [this] { scheduleSettings(); });
    a_connections << connect(doc, &RF25Doc::progressed, this, &RF25Panel::showProgress);
    a_connections << connect(doc, &RF25Doc::focusChanged, this, [this](const QString& tag) {
        if (currentTag() != tag) selectNode(tag);
    });
    // Closed: let go without comparing it (a QPointer's comparison casts what
    // is by now only a QWidget, which UBSan says is undefined).
    a_connections << connect(doc, &QObject::destroyed, this, [this] {
        for (const QMetaObject::Connection& c : a_connections) disconnect(c);
        a_connections.clear();
        a_doc.clear();
        fillStart();
        a_pages->setCurrentWidget(a_start);
    });
    a_pages->setCurrentWidget(a_splitter);
    a_shownTag.clear();
    rebuildTree();
    const Node* stack = doc->model().root.child(QStringLiteral("rf_stack"));
    selectNode(doc->focusedNode().isEmpty() ? (stack != nullptr ? stack->tag : doc->model().root.tag) : doc->focusedNode());
}

// ------------------------------------------------------------------ The tree

QTreeWidgetItem* RF25Panel::itemOf(const QString& tag) const
{
    QTreeWidgetItemIterator it(a_tree);
    while (*it) {
        if ((*it)->data(0, TagRole).toString() == tag) return *it;
        ++it;
    }
    return nullptr;
}

QString RF25Panel::currentTag() const
{
    return a_tree->currentItem() != nullptr ? a_tree->currentItem()->data(0, TagRole).toString() : QString();
}

void RF25Panel::selectNode(const QString& tag)
{
    if (QTreeWidgetItem* item = itemOf(tag)) {
        a_tree->setCurrentItem(item);
        a_tree->scrollToItem(item);
    }
}

bool RF25Panel::openNodeMenu(const QString& tag)
{
    QTreeWidgetItem* item = itemOf(tag);
    if (item == nullptr) return false;
    for (QTreeWidgetItem* up = item->parent(); up != nullptr; up = up->parent()) up->setExpanded(true);
    a_tree->setCurrentItem(item);
    a_tree->scrollToItem(item);
    const QRect at = a_tree->visualItemRect(item);
    if (at.isEmpty()) return false;
    // (What a right-click on it sends: the menu is opened by the handler
    //  of that signal, at the row under the point.)
    emit a_tree->customContextMenuRequested(at.center());
    return true;
}

void RF25Panel::addItems(QTreeWidgetItem* parent, const Node& node)
{
    for (const Node& c : node.children) {
        auto* item = new QTreeWidgetItem(parent);
        const NodeKind* k = kindOf(c);
        item->setText(0, nameOf(c));
        item->setIcon(0, glyph(k != nullptr ? k->icon : QString()));
        item->setData(0, TagRole, c.tag);
        Qt::ItemFlags flags = item->flags();
        if (k != nullptr && !k->fixed) flags |= Qt::ItemIsEditable;
        item->setFlags(flags);
        if (k != nullptr) item->setToolTip(0, k->title);
        if (!c.enabled) {
            QFont f = item->font(0);
            f.setItalic(true);
            item->setFont(0, f);
            item->setForeground(0, QApplication::palette().color(QPalette::Disabled, QPalette::Text));
        } else if (!c.visibility.isEmpty() && qucs_s::rf25::canHide(c)) {
            // Hidden in the view, or its frame alone: dimmed, not slanted
            // (slanted is disabled), as Multiphysics 3D marks its parts.
            item->setForeground(0, QApplication::palette().color(QPalette::Disabled, QPalette::Text));
        }
        addItems(item, c);
    }
}

void RF25Panel::rebuildTree()
{
    if (!a_doc) return;
    a_rebuilding = true;
    const QString current = currentTag();
    QSet<QString> collapsed;
    {
        QTreeWidgetItemIterator it(a_tree);
        while (*it) {
            if (!(*it)->isExpanded() && (*it)->childCount() > 0) collapsed.insert((*it)->data(0, TagRole).toString());
            ++it;
        }
    }
    const bool first = a_tree->topLevelItemCount() == 0;
    a_tree->clear();
    const Model& m = a_doc->model();
    auto* root = new QTreeWidgetItem(a_tree);
    root->setText(0, a_doc->getDocName().isEmpty() ? tr("untitled.qrf25") : QFileInfo(a_doc->getDocName()).fileName());
    root->setIcon(0, glyph(QStringLiteral("model")));
    root->setData(0, TagRole, m.root.tag);
    addItems(root, m.root);
    QTreeWidgetItemIterator it(a_tree);
    while (*it) {
        (*it)->setExpanded(first || !collapsed.contains((*it)->data(0, TagRole).toString()));
        ++it;
    }
    if (QTreeWidgetItem* item = itemOf(current)) a_tree->setCurrentItem(item);
    a_rebuilding = false;
    updateStatusColumn();
}

void RF25Panel::updateStatusColumn()
{
    if (!a_doc) return;
    // The root: the model's file, as it is named now (saved since, renamed).
    if (QTreeWidgetItem* root = a_tree->topLevelItem(0))
        root->setText(0, a_doc->getDocName().isEmpty() ? tr("untitled.qrf25") : QFileInfo(a_doc->getDocName()).fileName());
    const QColor grey = QApplication::palette().color(QPalette::Disabled, QPalette::Text);
    const QColor red(198, 40, 40);
    const Stack stack = a_doc->model().stack();
    // The Cutout as read: which of its regions are applied, and why one is
    // not - shown on its row and counted, where every enabled region read
    // "kept" or "taken out".
    QStringList cutSaid;
    const Cutout cut = cutoutOf(a_doc->model(), &cutSaid);
    QSet<QString> applied;
    for (const CutRegion& r : cut.regions) applied << r.tag;
    QTreeWidgetItemIterator it(a_tree);
    while (*it) {
        QTreeWidgetItem* item = *it;
        ++it;
        const QString tag = item->data(0, TagRole).toString();
        const Node* n = a_doc->model().find(tag);
        if (n == nullptr) continue;
        QString status;
        QColor colour = grey;
        if (n->type == QLatin1String("rf_model")) {
            const int missing = int(a_doc->problems().size());
            if (missing > 0) {
                status = tr("%1 missing").arg(missing);
                colour = red;
            } else {
                status = tr("whole");
            }
        } else if (n->type == QLatin1String("rf_stack")) {
            status = tr("%1 layer(s)").arg(stack.layers.size());
            if (!stack.ok()) colour = red;
        } else if (n->type == QLatin1String("rf_layout")) {
            if (a_doc->isBusy()) status = tr("being read");
            else if (!a_doc->layoutProblem().isEmpty()) {
                status = tr("not read");
                colour = red;
                item->setToolTip(0, a_doc->layoutProblem());
            } else if (a_doc->layout()) {
                status = tr("%1 shape(s)").arg(QLocale().toString(qlonglong(a_doc->layout()->shapeCount)));
            } else {
                status = tr("no file");
            }
        } else if (n->type == QLatin1String("rf_ports")) {
            status = tr("%1 port(s)").arg(n->children.size());
        } else if (n->type == QLatin1String("rf_cutout")) {
            int regions = 0;
            for (const Node& r : n->children) regions += r.enabled ? 1 : 0;
            status = !flagOf(*n, QStringLiteral("apply")) ? tr("not applied")
                   : regions == 0                         ? tr("the whole layout")
                   : int(applied.size()) < regions        ? tr("%1 of %2 region(s) applied").arg(applied.size()).arg(regions)
                                                          : tr("%1 region(s)").arg(regions);
            if (flagOf(*n, QStringLiteral("apply")) && int(applied.size()) < regions) {
                colour = red;
                item->setToolTip(1, cutSaid.join(QLatin1Char('\n')));
            }
        } else if (n->type == QLatin1String("rf_region")) {
            const Node* parent = a_doc->model().layout().child(QStringLiteral("rf_cutout"));
            const bool on = parent != nullptr && flagOf(*parent, QStringLiteral("apply")) && n->enabled;
            if (on && !applied.contains(tag)) {
                status = tr("cannot be read");
                colour = red;
                // (Its own, by its tag: by its name, R1 took R10's too.)
                QStringList why;
                for (const auto& [region, text] : cut.problems)
                    if (region == tag) why << text;
                item->setToolTip(1, why.join(QLatin1Char('\n')));
            } else {
                status = textOf(*n, QStringLiteral("action")) == QLatin1String("remove") ? tr("taken out") : tr("kept");
            }
        } else if (const Layer* layer = stack.named(nameOf(*n)); layer != nullptr && layer->tag == tag) {
            // A layer of the stack: how thick it is, and where it sits.
            if (layer->z1 > layer->z0)
                status = qucs_s::fem::formatQuantity(layer->z1 - layer->z0, qucs_s::fem::Dim::length());
            else if (layer->kind == Layer::Via)
                status = tr("%1 to %2").arg(layer->from, layer->to);
        }
        // What the view draws of it, where not all of it.
        if (n->enabled && qucs_s::rf25::canHide(*n) && !n->visibility.isEmpty()) {
            const QString shown = n->visibility == QLatin1String("hidden") ? tr("hidden") : tr("frame only");
            status = status.isEmpty() ? shown : tr("%1, %2").arg(status, shown);
        }
        item->setText(1, status);
        item->setForeground(1, colour);
    }
}

namespace {

QString importStackTip()
{
    return RF25Panel::tr("The stack of an HFSS™ 3D Layout XML stackup or an EMX process file, in place of this one");
}

QString exportStackTip()
{
    return RF25Panel::tr("This stack as an HFSS™ 3D Layout XML stackup or an EMX process file, or drawn as a PDF of its cross-section");
}

/// The kinds that may be added under \a n now, in its kind's order: what its
/// menu's Add offers, and the Stack's form its buttons for.
QStringList addableUnder(const Node& n)
{
    QStringList out;
    const NodeKind* k = kindOf(n);
    if (k == nullptr) return out;
    for (const QString& type : k->children) {
        const NodeKind* ck = nodeKind(type);
        if (ck == nullptr || ck->fixed) continue;
        if (ck->unique && n.child(type) != nullptr) continue;
        out << type;
    }
    return out;
}

} // namespace

QMenu* RF25Panel::menuFor(const QString& tag)
{
    if (!a_doc) return nullptr;
    const Model& m = a_doc->model();
    const Node* n = m.find(tag);
    if (n == nullptr) return nullptr;
    const NodeKind* k = kindOf(*n);
    auto* menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("rfNodeMenu"));
    // What may be added under it.
    if (k != nullptr && !k->children.isEmpty()) {
        // (The model's, and the Cutout's one kind: "Add Region" in the menu
        //  itself, not under an Add of one item.)
        const bool flat = n->type == QLatin1String("rf_model") || n->type == QLatin1String("rf_cutout");
        QMenu* add = flat ? menu : menu->addMenu(tr("Add"));
        for (const QString& type : addableUnder(*n)) {
            const NodeKind* ck = nodeKind(type);
            QAction* a = add->addAction(glyph(ck->icon), flat ? tr("Add %1").arg(ck->title) : ck->title, this,
                                        [this, tag, type] { addNode(tag, type); });
            a->setObjectName(QStringLiteral("rfAdd_") + type);
        }
        if (add != menu && add->actions().isEmpty()) {
            menu->removeAction(add->menuAction());
            add->deleteLater();
        }
        menu->addSeparator();
    }
    if (n->type == QLatin1String("rf_layout"))
        menu->addAction(tr("Read the Layout Again"), a_doc.data(), &RF25Doc::refreshLayout);
    if (n->type == QLatin1String("rf_stack")) {
        QAction* in = menu->addAction(tr("Import Stack…"), this, &RF25Panel::importStackFile);
        in->setObjectName(QStringLiteral("rfImportStackAction"));
        in->setStatusTip(importStackTip());
        QAction* out = menu->addAction(tr("Export Stack…"), this, &RF25Panel::exportStackFile);
        out->setObjectName(QStringLiteral("rfExportStackAction"));
        out->setStatusTip(exportStackTip());
    }
    // An analysis: run it, stop it, and what its result is for.
    if (n->type == QLatin1String("rf_sweep") || n->type == QLatin1String("rf_optimization")) {
        const bool running = a_doc->analysisRunning() == tag;
        if (running) {
            QAction* stop = menu->addAction(tr("Stop"), a_doc.data(), &RF25Doc::stopAnalysis);
            stop->setObjectName(QStringLiteral("rfStopAnalysisAction"));
        } else {
            QAction* run = menu->addAction(tr("Run"), this, [this, tag] {
                QString why;
                if (a_doc && !a_doc->runAnalysis(tag, &why)) QMessageBox::information(this, tr("Run"), why);
            });
            run->setObjectName(QStringLiteral("rfRunAnalysisAction"));
            run->setEnabled(!a_doc->isAnalysing());
        }
        const bool kept = n->props.value(QLatin1String("result")).isObject();
        if (n->type == QLatin1String("rf_sweep")) {
            QAction* files = menu->addAction(tr("Write Touchstone Files"), this, [this, tag] {
                QStringList written;
                QString why;
                if (!a_doc) return;
                if (a_doc->writeSweepTouchstones(tag, &written, &why))
                    QMessageBox::information(this, tr("Write Touchstone Files"), tr("Written beside the model: %1").arg(written.join(QStringLiteral(", "))));
                else
                    QMessageBox::information(this, tr("Write Touchstone Files"), why);
            });
            files->setObjectName(QStringLiteral("rfSweepTouchstoneAction"));
            files->setEnabled(kept && !running);
        } else {
            QAction* apply = menu->addAction(tr("Apply Optimum"), this, [this, tag] {
                QStringList written;
                QString why;
                if (a_doc && !a_doc->applyOptimum(tag, 0, &written, &why)) QMessageBox::information(this, tr("Apply Optimum"), why);
            });
            apply->setObjectName(QStringLiteral("rfApplyOptimumAction"));
            apply->setEnabled(kept && !running);
        }
    }
    if (!menu->actions().isEmpty() && !menu->actions().last()->isSeparator()) menu->addSeparator();
    const bool editable = k != nullptr && !k->fixed;
    if (editable) {
        menu->addAction(tr("Rename"), this, [this, tag] {
            if (QTreeWidgetItem* item = itemOf(tag)) a_tree->editItem(item, 0);
        });
        menu->addAction(tr("Duplicate"), this, [this, tag] { duplicateNode(tag); });
        menu->addAction(n->enabled ? tr("Disable") : tr("Enable"), this, [this, tag, on = !n->enabled] { setNodeEnabled(tag, on); });
        // A layer of the stack: the two states of the view it is not in
        // (Hide and Frame Only when shown...), as Multiphysics 3D's parts.
        if (qucs_s::rf25::canHide(*n)) {
            using V = RF25Doc::Visibility;
            const V now = a_doc->visibility(tag);
            const auto state = [&](const QString& text, const char* name, V v) {
                if (now == v) return;
                QAction* a = menu->addAction(text, this, [this, tag, v] {
                    if (a_doc) a_doc->setVisibility(tag, v);
                });
                a->setObjectName(QLatin1String(name));
            };
            state(tr("Show"), "rfShowLayer", V::Shown);
            state(tr("Hide"), "rfHideLayer", V::Hidden);
            state(tr("Frame Only"), "rfFrameLayer", V::Frame);
        }
        menu->addAction(tr("Move Up"), this, [this, tag] { moveNode(tag, -1); });
        menu->addAction(tr("Move Down"), this, [this, tag] { moveNode(tag, 1); });
        QAction* del = menu->addAction(tr("Delete"), this, [this, tag] { removeNode(tag); });
        del->setShortcut(QKeySequence::Delete);
    }
    return menu;
}

namespace {

QString stackFilters()
{
    return RF25Panel::tr("HFSS™ 3D Layout XML stackups") + QStringLiteral(" (*.xml);;") + RF25Panel::tr("EMX process files")
           + QStringLiteral(" (*.proc)");
}

/// What Export Stack… offers: the two stack files, and a drawing.
QString stackExportFilters()
{
    return stackFilters() + QStringLiteral(";;") + RF25Panel::tr("PDF drawings of the cross-section") + QStringLiteral(" (*.pdf)");
}

} // namespace

void RF25Panel::importStackFile()
{
    if (!a_doc) return;
    const QString title = tr("Import Stack");
    const QString name = a_doc->getDocName();
    const QString file = QFileDialog::getOpenFileName(this, title, name.isEmpty() ? QDir::homePath() : QFileInfo(name).absolutePath(),
                                                      tr("Stack files") + QStringLiteral(" (*.xml *.proc);;") + stackFilters() + QStringLiteral(";;")
                                                          + tr("All files") + QStringLiteral(" (*)"));
    if (file.isEmpty() || !a_doc) return;
    QString why;
    QStringList notes;
    StackRead read;
    if (!a_doc->importStack(file, &read, &notes, &why)) {
        QMessageBox::warning(this, title, why);
        return;
    }
    QStringList said{tr("The stack of %1, from the bottom up: %2.").arg(QFileInfo(file).fileName(), read.layers.join(QStringLiteral(", ")))};
    if (!read.rows.isEmpty()) said << tr("The layer map has %n row(s) of it for its layers.", nullptr, int(read.rows.size()));
    said << notes;
    QMessageBox::information(this, title, said.join(QStringLiteral("\n\n")));
}

void RF25Panel::exportStackFile()
{
    if (!a_doc) return;
    const QString title = tr("Export Stack");
    const QString name = a_doc->getDocName();
    const QString suggested = name.isEmpty() ? QDir::home().filePath(QStringLiteral("stack.xml"))
                                             : QFileInfo(name).dir().filePath(QFileInfo(name).completeBaseName() + QStringLiteral("_stack.xml"));
    QString filter;
    QString file = QFileDialog::getSaveFileName(this, title, suggested, stackExportFilters(), &filter);
    if (file.isEmpty() || !a_doc) return;
    // (No suffix typed: the one of the kind chosen.)
    if (!stackFormatOf(file))
        file += filter.contains(QLatin1String("*.proc")) ? QStringLiteral(".proc")
                : filter.contains(QLatin1String("*.pdf")) ? QStringLiteral(".pdf")
                                                           : QStringLiteral(".xml");
    QString why;
    StackWritten written;
    if (!a_doc->exportStack(file, &written, &why, a_stackEnded)) {
        QMessageBox::warning(this, title, why);
        return;
    }
    QStringList said{stackFormatOf(file) == StackFormat::Pdf
                         ? tr("%1 written: a drawing of %2 layer(s) and %3 via(s) on %4 page(s).")
                               .arg(QDir::toNativeSeparators(file)).arg(written.layers).arg(written.vias).arg(written.pages)
                         : tr("%1 written: %2 layer(s), %3 via(s), %4 GDSII layer(s) named.")
                               .arg(QDir::toNativeSeparators(file)).arg(written.layers).arg(written.vias).arg(written.mapped)};
    said << written.notes;
    QMessageBox::information(this, title, said.join(QStringLiteral("\n\n")));
}

QString RF25Panel::addNode(const QString& parentTag, const QString& type)
{
    if (!a_doc) return {};
    Model m = a_doc->model();
    Node node = m.make(type);
    const NodeKind* k = kindOf(node);
    if (k == nullptr) return {};
    QString why;
    Node* added = m.add(parentTag, node, -1, &why);
    if (added == nullptr) {
        misc::reportError(why);
        return {};
    }
    const QString tag = added->tag;
    a_doc->setModel(m, tr("Add %1").arg(k->title));
    selectNode(tag);
    return tag;
}

bool RF25Panel::removeNode(const QString& tag)
{
    if (!a_doc) return false;
    Model m = a_doc->model();
    const Node* n = m.find(tag);
    if (n == nullptr) return false;
    const QString name = nameOf(*n);
    QString why;
    if (!m.remove(tag, &why)) {
        misc::reportError(why);
        return false;
    }
    a_doc->setModel(m, tr("Delete %1").arg(name));
    return true;
}

bool RF25Panel::duplicateNode(const QString& tag)
{
    if (!a_doc) return false;
    Model m = a_doc->model();
    int index = -1;
    Node* parent = m.parentOf(tag, &index);
    if (parent == nullptr) return false;
    Node copy = parent->children[std::size_t(index)];
    const NodeKind* k = kindOf(copy);
    if (k == nullptr || k->fixed) return false;
    // New tags throughout, and a name of its own: the layer map and the
    // ports name a layer, and two of a name would be one layer to them.
    std::function<void(Node&)> clearTags = [&](Node& n) {
        n.tag.clear();
        for (Node& c : n.children) clearTags(c);
    };
    clearTags(copy);
    const QString was = copy.label;
    if (!was.isEmpty()) {
        QStringList taken;
        for (const Node& c : parent->children) taken << c.label;
        QString name = was + tr(" (copy)");
        for (int i = 2; taken.contains(name); ++i) name = was + tr(" (copy %1)").arg(i);
        copy.label = name;
    }
    Node* added = m.add(parent->tag, copy, index + 1);
    if (added == nullptr) return false;
    const QString newTag = added->tag;
    a_doc->setModel(m, tr("Duplicate %1").arg(was.isEmpty() ? k->title : was));
    selectNode(newTag);
    return true;
}

bool RF25Panel::moveNode(const QString& tag, int by)
{
    if (!a_doc) return false;
    Model m = a_doc->model();
    int index = -1;
    Node* parent = m.parentOf(tag, &index);
    if (parent == nullptr) return false;
    const int to = index + by;
    if (to < 0 || to >= int(parent->children.size())) return false;
    // Not past a fixed node (the layout's map and its processing stay put).
    const NodeKind* other = kindOf(parent->children[std::size_t(to)]);
    if (other != nullptr && other->fixed) return false;
    std::swap(parent->children[std::size_t(index)], parent->children[std::size_t(to)]);
    a_doc->setModel(m, by < 0 ? tr("Move Up") : tr("Move Down"));
    selectNode(tag);
    return true;
}

bool RF25Panel::setNodeEnabled(const QString& tag, bool enabled)
{
    if (!a_doc) return false;
    return a_doc->editNode(tag, [enabled](Node& n) { n.enabled = enabled; }, enabled ? tr("Enable") : tr("Disable"));
}

bool RF25Panel::renameNode(const QString& tag, const QString& label)
{
    if (!a_doc) return false;
    Model m = a_doc->model();
    Node* n = m.find(tag);
    if (n == nullptr) return false;
    const NodeKind* k = kindOf(*n);
    const QString name = label.trimmed();
    const QString old = n->label;
    if (name == old) return false;
    // A layer of the stack is named by the layer map, the vias and the
    // ports: renamed here, it is renamed there too, or they would point at
    // a layer that is gone.
    const bool layer = k != nullptr && k->group == QLatin1String("stack");
    if (layer && !name.isEmpty())
        for (const Node& c : m.stackNode().children)
            if (c.tag != tag && c.label == name) {
                misc::reportError(tr("%1 is another layer's name: the layer map, the vias and the ports name a layer, "
                                     "so each needs a name of its own.")
                                      .arg(name));
                rebuildTree();
                return false;
            }
    // (Nor another node's tag: a node is found by its tag or its label.)
    if (const Node* other = m.taggedAs(name, tag)) {
        misc::reportError(tr("\"%1\" is %2's tag: a node is found by its tag or its label, so this one would be found as that. "
                             "Give it another name.")
                              .arg(name, nameOf(*other)));
        rebuildTree();
        return false;
    }
    // (A port or a terminal is named by the ports' returns and pairs: they
    // follow it.)
    const QString oldName = portName(*n);
    n->label = name == (k != nullptr ? k->title : QString()) ? QString() : name;
    if (layer) m.renameLayer(old, n->label);
    if (k != nullptr && k->group == QLatin1String("port")) m.renamePort(oldName, portName(*n));
    a_doc->setModel(m, tr("Rename"));
    return true;
}

bool RF25Panel::eventFilter(QObject* watched, QEvent* event)
{
    // (An item's name being edited: its editor has the keys, not the tree.)
    if (watched == a_tree && event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        const QString tag = currentTag();
        if ((key->key() == Qt::Key_Delete || key->key() == Qt::Key_Backspace) && !tag.isEmpty()) {
            removeNode(tag);
            return true;
        }
        if (key->key() == Qt::Key_F2 && !tag.isEmpty()) {
            if (QTreeWidgetItem* item = itemOf(tag)) a_tree->editItem(item, 0);
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

// ------------------------------------------------------------------ The settings

QString RF25Panel::solvingSaid() const
{
    return a_doc->frequenciesToSolve() > 0
               ? tr("Solving full-wave: %1 of %2 frequencies…").arg(a_doc->frequenciesSolved()).arg(a_doc->frequenciesToSolve())
               : a_doc->solvingSaid();
}

void RF25Panel::showProgress()
{
    // A solve's count moved on: the Results' line says it, in place. The
    // form made again at each count (every 400 ms while a solve ran) lost
    // what the user had open in it - a list dropped down, the place
    // scrolled to - and drew the whole panel again, so the GUI kept
    // refreshing while RF 2.5D solved.
    if (!a_doc || !a_doc->isSolving()) return;
    const Node* n = a_doc->model().find(a_shownTag);
    if (n == nullptr || n->type != QLatin1String("rf_results") || a_shownTag != currentTag()) return;
    auto* report = a_form->findChild<QLabel*>(QStringLiteral("rfNodeReport"));
    const QString text = QStringLiteral("• ") + solvingSaid();
    if (report != nullptr && report->text() != text) report->setText(text);
}

void RF25Panel::scheduleSettings()
{
    if (a_settingsPending) return;
    a_settingsPending = true;
    QTimer::singleShot(0, this, [this] {
        a_settingsPending = false;
        showSettings();
    });
}

void RF25Panel::commit(const QString& key, const QJsonValue& value, const QString& what)
{
    if (!a_doc || a_shownTag.isEmpty()) return;
    const Node* n = a_doc->model().find(a_shownTag);
    if (n == nullptr || valueOf(*n, key) == value) return;
    a_focusKey = key;
    const NodeKind* k = kindOf(*n);
    const PropertyDef* p = k != nullptr ? k->property(key) : nullptr;
    a_doc->editNode(a_shownTag, [key, value](Node& node) { node.props.insert(key, value); },
                    what.isEmpty() ? tr("Change %1").arg(p != nullptr ? p->label : key) : what);
}

QString RF25Panel::check(const QString& text, const qucs_s::fem::Dim& expected, bool* bad) const
{
    *bad = false;
    if (!a_doc) return {};
    if (text.trimmed().isEmpty()) return tr("not given");
    qucs_s::fem::Scope scope(&qucs_s::fem::Scope::builtins());
    for (const qucs_s::fem::Model::Parameter& p : a_doc->model().parameters()) {
        const qucs_s::fem::Expression e = qucs_s::fem::Expression::compile(p.expression, scope);
        if (e.isValid() && e.isConstant()) scope.setConstant(p.name, e.constant(), e.dim());
    }
    const qucs_s::fem::Expression e = qucs_s::fem::Expression::compile(text, scope);
    if (!e.isValid()) {
        *bad = true;
        return e.error();
    }
    if (!e.isConstant()) return tr("it is not a constant here");
    QString said = QStringLiteral("= %1").arg(qucs_s::fem::formatQuantity(e.constant(), e.dim().isNone() ? expected : e.dim()));
    if (!e.dim().isNone() && !expected.isNone() && !(e.dim() == expected))
        said += tr(" - but %1 is expected").arg(qucs_s::fem::dimName(expected));
    return said;
}

void RF25Panel::showSettings()
{
    if (!a_doc) return;
    const QString tag = currentTag();
    const Model& m = a_doc->model();
    const Node* n = m.find(tag);
    // The editor with the focus keeps it when only its value came back.
    QWidget* focused = QApplication::focusWidget();
    const bool editingHere = focused != nullptr && a_form->isAncestorOf(focused) && tag == a_shownTag;
    if (editingHere && (qobject_cast<QLineEdit*>(focused) != nullptr || qobject_cast<QTableWidget*>(focused) != nullptr
                        || focused->parent()->inherits("QTableWidget")))
        return;   // (its commit rebuilds the form when it has ended)
    if (tag != a_shownTag) a_exportSaid.clear();
    a_shownTag = tag;
    a_editors.clear();
    delete a_form;
    a_form = new QWidget;
    a_form->setObjectName(QStringLiteral("rfSettings"));
    auto* v = new QVBoxLayout(a_form);
    v->setContentsMargins(8, 6, 8, 6);
    if (n == nullptr) {
        a_scroll->setWidget(a_form);
        return;
    }
    const NodeKind* k = kindOf(*n);
    v->addWidget(new QLabel(QStringLiteral("<b>%1</b> <span style='color:gray'>(%2)</span>")
                                .arg((k != nullptr ? k->title : n->type).toHtmlEscaped(), n->tag.toHtmlEscaped()),
                            a_form));
    if (k != nullptr && !k->help.isEmpty()) {
        auto* help = new QLabel(k->help, a_form);
        help->setWordWrap(true);
        QPalette pal = help->palette();
        pal.setColor(QPalette::WindowText, pal.color(QPalette::Disabled, QPalette::WindowText));
        help->setPalette(pal);
        v->addWidget(help);
    }
    auto* form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setLabelAlignment(Qt::AlignLeft);
    if (k != nullptr && !k->fixed) {
        auto* label = new QLineEdit(n->label, a_form);
        label->setObjectName(QStringLiteral("rfLabel"));
        connect(label, &QLineEdit::editingFinished, this, [this, tag, label] {
            const Node* now = a_doc ? a_doc->model().find(tag) : nullptr;
            if (now != nullptr && label->text() != now->label) renameNode(tag, label->text());
        });
        form->addRow(k->group == QLatin1String("stack") ? tr("Name") : tr("Label"), label);
        a_editors.insert(QStringLiteral("label"), label);
    }
    if (k != nullptr)
        for (const PropertyDef& p : k->properties) {
            if (!qucs_s::fem::propertyVisible(*n, p, k)) continue;
            QWidget* editor = makeEditor(*n, p);
            if (editor == nullptr) continue;
            editor->setToolTip(editor->toolTip().isEmpty() ? p.tooltip : editor->toolTip());
            // (A row of widgets - a file and its browse button - puts its
            // own line edit in: that, not the row, is what is typed into.)
            if (!a_editors.contains(p.key)) a_editors.insert(p.key, editor);
            if (p.kind == PropertyDef::Rows) {
                form->addRow(new QLabel(QStringLiteral("<b>%1</b>").arg(p.label.toHtmlEscaped()), a_form));
                form->addRow(editor);
            } else {
                auto* label = new QLabel(p.label, a_form);
                label->setToolTip(p.tooltip);
                label->setWordWrap(true);
                form->addRow(label, editor);
            }
        }
    v->addLayout(form);
    // The Stack's menu, in its form as well: what may be added under it,
    // and its stack to and from a file.
    if (n->type == QLatin1String("rf_stack")) {
        auto* addRow = new QWidget(a_form);
        auto* h = new QHBoxLayout(addRow);
        h->setContentsMargins(0, 0, 0, 0);
        h->addWidget(new QLabel(tr("Add"), addRow));
        const QString tag = n->tag;
        for (const QString& type : addableUnder(*n)) {
            const NodeKind* ck = nodeKind(type);
            auto* add = new QPushButton(glyph(ck->icon), ck->title, addRow);
            add->setObjectName(QStringLiteral("rfStackAdd_") + type);
            add->setToolTip(tr("Adds a %1 to the stack, as the menu's Add does").arg(ck->title.toLower()));
            connect(add, &QPushButton::clicked, this, [this, tag, type] { addNode(tag, type); });
            h->addWidget(add);
        }
        h->addStretch(1);
        v->addWidget(addRow);
        auto* fileRow = new QWidget(a_form);
        auto* f = new QHBoxLayout(fileRow);
        f->setContentsMargins(0, 0, 0, 0);
        auto* in = new QPushButton(tr("Import Stack…"), fileRow);
        in->setObjectName(QStringLiteral("rfImportStackButton"));
        in->setToolTip(importStackTip());
        connect(in, &QPushButton::clicked, this, &RF25Panel::importStackFile);
        auto* out = new QPushButton(tr("Export Stack…"), fileRow);
        out->setObjectName(QStringLiteral("rfExportStackButton"));
        out->setToolTip(exportStackTip());
        connect(out, &QPushButton::clicked, this, &RF25Panel::exportStackFile);
        f->addWidget(in);
        f->addWidget(out);
        // (A drawing's dielectrics with shapes: where they are, or without
        //  end as the files have them.)
        auto* ends = new QCheckBox(tr("Draw dielectrics with shapes where they end"), fileRow);
        ends->setObjectName(QStringLiteral("rfStackEndedCheck"));
        ends->setToolTip(tr("In a drawing (.pdf) of the stack, a dielectric the layout gives shapes is drawn there only "
                            "inside them, shaded round the metals, what is beyond them beside. Off, every layer is drawn "
                            "without end. The stack files (.xml, .proc) say no extent either way."));
        ends->setChecked(a_stackEnded);
        connect(ends, &QCheckBox::toggled, this, [this](bool on) { a_stackEnded = on; });
        f->addWidget(ends);
        f->addStretch(1);
        v->addWidget(fileRow);
    }
    // The Cutout's Add Region, in its form as well as its menu.
    if (n->type == QLatin1String("rf_cutout")) {
        auto* row = new QWidget(a_form);
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        const QString tag = n->tag;
        const NodeKind* rk = nodeKind(QStringLiteral("rf_region"));
        auto* add = new QPushButton(glyph(rk->icon), tr("Add Region"), row);
        add->setObjectName(QStringLiteral("rfCutoutAddRegion"));
        add->setToolTip(tr("Adds a region to the cutout, as the menu's Add Region does"));
        connect(add, &QPushButton::clicked, this, [this, tag] { addNode(tag, QStringLiteral("rf_region")); });
        h->addWidget(add);
        h->addStretch(1);
        v->addWidget(row);
    }
    // An export writes: the button that does it, and what it said - an
    // equivalent circuit's values and how well it fits too.
    const bool palace = n->type == QLatin1String("rf_palace");
    const bool shapesOut = n->type == QLatin1String("rf_mp3d") || palace || n->type == QLatin1String("rf_gds") || n->type == QLatin1String("rf_dxf");
    if (n->type == QLatin1String("rf_touchstone") || n->type == QLatin1String("rf_circuit") || shapesOut) {
        const bool circuit = n->type == QLatin1String("rf_circuit");
        auto* write = new QPushButton(tr("Write"), a_form);
        write->setObjectName(QStringLiteral("rfWriteExport"));
        write->setToolTip(circuit ? tr("Fits a lumped circuit to the full-wave solve of the ports and writes it. The model "
                                       "must be solved full-wave first.")
                          : n->type == QLatin1String("rf_mp3d")
                              ? tr("Writes the model as a 3D model of Multiphysics 3D (.qfem3d), with the GDSII file of its shapes "
                                   "beside it; Open in Multiphysics 3D opens it. No solve is needed: its shapes as processed.")
                          : palace ? tr("Writes the model as a Palace project: its configuration (.json) and its mesh (.msh) beside "
                                        "it, to run as it is with \"palace -np 4 <name>.json\" in their folder. No solve is needed.")
                          : shapesOut ? tr("Writes the shapes as processed. No solve is needed.")
                                      : tr("Writes the file at the study's own frequencies. The model must be solved first."));
        auto* said = new QLabel(a_form);
        said->setObjectName(QStringLiteral("rfExportSaid"));
        said->setWordWrap(true);
        said->setTextInteractionFlags(Qt::TextSelectableByMouse);
        // (Said again when the form is made again - a solve's end, a state
        // changed: deferred, that came after the click on a slow runner and
        // took what it said away, CI of d7facd8.)
        said->setText(a_exportSaid);
        said->setVisible(!a_exportSaid.isEmpty());
        const QString tag = n->tag;
        connect(write, &QPushButton::clicked, this, [this, tag, said, circuit, shapesOut, palace] {
            if (a_doc == nullptr) return;
            QString why;
            if (shapesOut) {
                QStringList notes;
                const QStringList written = a_doc->writeLayoutExport(tag, &notes, &why);
                if (written.isEmpty()) {
                    a_exportSaid = tr("It could not be written: %1").arg(why);
                } else {
                    QStringList names;
                    for (const QString& w : written) names << QDir::toNativeSeparators(w);
                    a_exportSaid = (palace                ? tr("Written to %1, its mesh %2 beside it.").arg(names.at(0), QFileInfo(written.value(1)).fileName())
                                    : written.size() > 1 ? tr("Written to %1, its shapes read from %2.").arg(names.at(0), QFileInfo(written.at(1)).fileName())
                                                         : tr("Written to %1.").arg(names.at(0)))
                                   + (notes.isEmpty() ? QString() : QLatin1Char(' ') + notes.join(QLatin1Char(' ')));
                }
                if (QPushButton* open = a_form->findChild<QPushButton*>(QStringLiteral("rfOpenExport")))
                    open->setEnabled(QFileInfo::exists(a_doc->exportPath(tag)));
                said->setText(a_exportSaid);
                said->show();
                return;
            }
            const QString path = a_doc->writeExport(tag, &why);
            if (path.isEmpty()) {
                a_exportSaid = tr("It could not be written: %1").arg(why);
            } else if (circuit) {
                const std::optional<qucs_s::rf25::EquivalentCircuit> fitted = a_doc->equivalentCircuit();
                a_exportSaid = tr("Written to %1. %2").arg(path, fitted ? fitted->lines.join(QLatin1Char(' ')) : QString());
            } else {
                a_exportSaid = tr("Written to %1.").arg(path);
            }
            said->setText(a_exportSaid);
            said->show();
        });
        v->addWidget(write);
        // A 3D model written: opened in Multiphysics 3D, to be looked at.
        if (n->type == QLatin1String("rf_mp3d")) {
            auto* open = new QPushButton(tr("Open in Multiphysics 3D"), a_form);
            open->setObjectName(QStringLiteral("rfOpenExport"));
            open->setToolTip(tr("Opens the 3D model written last in a Multiphysics 3D tab (one open already is reloaded from the file)"));
            open->setEnabled(QFileInfo::exists(a_doc->exportPath(tag)));
            connect(open, &QPushButton::clicked, this, [this, tag] {
                if (a_doc) emit openFileRequested(a_doc->exportPath(tag));
            });
            v->addWidget(open);
        }
        v->addWidget(said);
    }
    // What this node did, where it is one that does something: the
    // processing's steps under the Processing, the cells and what they
    // would cost under the Mesh, both made of the layout as read.
    QStringList did;
    const std::shared_ptr<const Processed> processed = a_doc->processed();
    const std::shared_ptr<const Mesh> mesh = a_doc->mesh();
    QStringList cannot;
    const bool itsOwn = n->type == QLatin1String("rf_processing") || n->type == QLatin1String("rf_mesh")
                        || n->type == QLatin1String("rf_layout") || n->type == QLatin1String("rf_cutout");
    // (The Results node is not one of those: what it shows is of the last
    // solve, which a run of the shapes and the mesh has already thrown
    // away, so it says so for itself.)
    if (n->type == QLatin1String("rf_processing")) {
        if (processed) {
            did = processed->report.lines;
            cannot = processed->problems;
        }
    } else if (n->type == QLatin1String("rf_mesh")) {
        if (mesh) {
            did = mesh->lines;
            cannot = mesh->problems;
        }
    } else if (n->type == QLatin1String("rf_layout")) {
        if (processed)
            did << tr("%1 shape(s) sent to a layer of the stack, %2 left out by the map.")
                       .arg(processed->report.read).arg(processed->report.ignored);
    } else if (n->type == QLatin1String("rf_cutout")) {
        // What its regions did to the layout as read, and those that
        // cannot be read.
        const Cutout cutout = cutoutOf(m, &cannot);
        if (!cutout.isEmpty() && processed)
            did << tr("%1 shape(s) cut along the regions' edges, %2 masked.").arg(processed->report.cut).arg(processed->report.masked);
        else if (cutout.isEmpty() && cannot.isEmpty())
            did << (flagOf(*n, QStringLiteral("apply")) ? tr("No region: the whole layout is solved.")
                                                        : tr("Not applied: the whole layout is solved."));
    } else if (n->type == QLatin1String("rf_results")) {
        // What the solve found, where there is one: the ports' S of a
        // full-wave solve, or the capacitance of each net and each as a line.
        if (a_doc->isSolving()) {
            did << solvingSaid();
        } else if (a_doc->fullWave() && a_doc->fullWave()->ok()) {
            did = a_doc->fullWave()->lines;
            did += a_doc->fullWaveSummary();
            if (!a_doc->currentsSaid().isEmpty()) did << a_doc->currentsSaid();
        } else if (a_doc->extraction() && a_doc->extraction()->ok()) {
            did = a_doc->solvedLines();
            did += a_doc->lineSummary();
            did += a_doc->sParameterSummary();
            did += a_doc->inductanceSummary();
        } else if (!a_doc->solveProblem().isEmpty()) {
            cannot << a_doc->solveProblem();
        } else {
            did << (a_doc->studyIsFullWave() ? tr("Nothing is solved yet: the tab's Solve finds the ports' S at the "
                                                  "study's frequencies.")
                                             : tr("Nothing is solved yet: the tab's Solve finds the capacitance of the "
                                                  "conductors."));
        }
    } else if (n->type == QLatin1String("rf_current_density")) {
        // How the currents are drawn, as they are; or why there are none.
        const std::shared_ptr<const FullWave> solved = a_doc->fullWave();
        if (a_doc->isSolving()) did << solvingSaid();
        else if (!solved || !solved->ok()) did << tr("No full-wave solve to draw the currents of: a full-wave study's Solve finds them.");
        else if (!a_doc->currentsShown()) did << tr("The currents are not drawn: tick the box below, or the tab's Currents.");
        else if (!a_doc->currentsSaid().isEmpty()) did << a_doc->currentsSaid();
    }
    if (a_doc->isPreparing() && itsOwn) {
        did.clear();
        cannot.clear();
        did << tr("Being made…");
    }
    if (!did.isEmpty()) {
        auto* report = new QLabel(QStringLiteral("• ") + did.join(QStringLiteral("\n• ")), a_form);
        report->setObjectName(QStringLiteral("rfNodeReport"));
        report->setWordWrap(true);
        report->setTextInteractionFlags(Qt::TextSelectableByMouse);
        v->addWidget(report);
    }
    // A full-wave solve's currents: whether they are drawn, of which port
    // driven alone, at which of its frequencies.
    const std::shared_ptr<const FullWave> wave = a_doc->fullWave();
    if ((n->type == QLatin1String("rf_results") || n->type == QLatin1String("rf_current_density")) && !a_doc->isSolving() && wave && wave->ok()) {
        auto* row = new QWidget(a_form);
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        auto* shown = new QCheckBox(tr("Draw the currents, driven at"), row);
        shown->setObjectName(QStringLiteral("rfCurrentsShown"));
        shown->setChecked(a_doc->currentsShown());
        auto* port = new QComboBox(row);
        port->setObjectName(QStringLiteral("rfCurrentsPort"));
        port->addItems(wave->portNames);
        port->setCurrentIndex(std::clamp(a_doc->currentsPort(), 0, int(wave->portNames.size()) - 1));
        auto* at = new QComboBox(row);
        at->setObjectName(QStringLiteral("rfCurrentsFrequency"));
        for (const double f : wave->frequencies) at->addItem(tr("%1 GHz").arg(f / 1e9, 0, 'g', 4));
        const int last = int(wave->frequencies.size()) - 1;
        at->setCurrentIndex(a_doc->currentsFrequency() < 0 || a_doc->currentsFrequency() > last ? last : a_doc->currentsFrequency());
        h->addWidget(shown);
        h->addWidget(port);
        h->addWidget(new QLabel(tr("at"), row));
        h->addWidget(at, 1);
        connect(shown, &QCheckBox::toggled, this, [this](bool on) {
            if (a_doc) a_doc->setCurrentsShown(on);
        });
        connect(port, qOverload<int>(&QComboBox::activated), this, [this, at](int index) {
            if (a_doc) a_doc->setCurrentsOf(index, at->currentIndex());
        });
        connect(at, qOverload<int>(&QComboBox::activated), this, [this, port](int index) {
            if (a_doc) a_doc->setCurrentsOf(port->currentIndex(), index);
        });
        v->addWidget(row);
    }
    // What is missing, where it is about this node: the stack's problems
    // under the stack, the whole model's under the model.
    QStringList said = cannot;
    if (n->type == QLatin1String("rf_model")) said = a_doc->problems();
    else if (n->type == QLatin1String("rf_stack")) said = m.stack().problems;
    else if (n->type == QLatin1String("rf_layout") && !a_doc->layoutProblem().isEmpty()) said << a_doc->layoutProblem();
    if (!said.isEmpty()) {
        auto* problems = new QLabel(QStringLiteral("• ") + said.join(QStringLiteral("\n• ")), a_form);
        problems->setObjectName(QStringLiteral("rfNodeProblems"));
        problems->setWordWrap(true);
        problems->setStyleSheet(QStringLiteral("QLabel { color: rgb(198, 40, 40); }"));
        v->addWidget(problems);
    }
    v->addStretch(1);
    a_scroll->setWidget(a_form);
    if (QWidget* again = a_editors.value(a_focusKey)) {
        // Back to where the user was.
        again->setFocus();
        a_focusKey.clear();
    }
}

QWidget* RF25Panel::makeEditor(const Node& node, const PropertyDef& p)
{
    const QString key = p.key;
    switch (p.kind) {
    case PropertyDef::Expression: {
        // Checked as it is typed: its value, or why it is not one.
        auto* edit = new QLineEdit(textOf(node, key), a_form);
        edit->setObjectName(QStringLiteral("rfEdit_") + key);
        if (!p.unit.isEmpty()) edit->setPlaceholderText(p.unit);
        const auto say = [this, edit, expected = p.dim()] {
            bool bad = false;
            const QString said = check(edit->text(), expected, &bad);
            edit->setToolTip(said);
            QPalette pal = edit->palette();
            pal.setColor(QPalette::Text, bad ? QColor(198, 40, 40) : QApplication::palette().color(QPalette::Text));
            edit->setPalette(pal);
        };
        say();
        connect(edit, &QLineEdit::textEdited, this, [say](const QString&) { say(); });
        connect(edit, &QLineEdit::editingFinished, this, [this, key, edit] { commit(key, edit->text().trimmed()); });
        return edit;
    }
    case PropertyDef::Text: {
        auto* edit = new QLineEdit(textOf(node, key), a_form);
        edit->setObjectName(QStringLiteral("rfEdit_") + key);
        // A layer of the stack by name (a via's metals, a port's
        // conductor, a terminal's metal): those of the stack offered.
        if (key == QLatin1String("conductor") || key == QLatin1String("from") || key == QLatin1String("to")
            || key == QLatin1String("metal")) {
            auto* w = new QWidget(a_form);
            auto* h = new QHBoxLayout(w);
            h->setContentsMargins(0, 0, 0, 0);
            auto* pick = new QToolButton(w);
            pick->setText(QStringLiteral("…"));
            pick->setObjectName(QStringLiteral("rfPick_") + key);
            pick->setPopupMode(QToolButton::InstantPopup);
            auto* menu = new QMenu(pick);
            QStringList names = a_doc ? a_doc->model().stack().conductors() : QStringList();
            if (key != QLatin1String("conductor") && key != QLatin1String("metal")) names << QStringLiteral("ground");
            for (const QString& name : names)
                menu->addAction(name, this, [this, key, edit, name] {
                    edit->setText(name);
                    commit(key, name);
                });
            pick->setMenu(menu);
            edit->setParent(w);
            h->addWidget(edit, 1);
            h->addWidget(pick);
            connect(edit, &QLineEdit::editingFinished, this, [this, key, edit] { commit(key, edit->text().trimmed()); });
            a_editors.insert(key, edit);   // (the line, not the row: the tests type into it)
            return w;
        }
        // A region's layers: the stack's metals and vias, each taken in or
        // out from its menu.
        if (key == QLatin1String("layers") && node.type == QLatin1String("rf_region")) {
            auto* w = new QWidget(a_form);
            auto* h = new QHBoxLayout(w);
            h->setContentsMargins(0, 0, 0, 0);
            edit->setParent(w);
            edit->setPlaceholderText(tr("every layer"));
            auto* pick = new QToolButton(w);
            pick->setText(QStringLiteral("…"));
            pick->setObjectName(QStringLiteral("rfPick_") + key);
            pick->setPopupMode(QToolButton::InstantPopup);
            auto* menu = new QMenu(pick);
            const QStringList chosen = namesOf(node, key);
            if (a_doc)
                for (const Layer& layer : a_doc->model().stack().layers) {
                    if (layer.kind != Layer::Metal && layer.kind != Layer::Via) continue;
                    QAction* a = menu->addAction(layer.name);
                    a->setCheckable(true);
                    a->setChecked(chosen.contains(layer.name));
                    connect(a, &QAction::toggled, this, [this, key, name = layer.name](bool on) {
                        const Node* now = a_doc ? a_doc->model().find(a_shownTag) : nullptr;
                        if (now == nullptr) return;
                        QStringList list = namesOf(*now, key);
                        if (on && !list.contains(name)) list << name;
                        if (!on) list.removeAll(name);
                        commit(key, list.join(QStringLiteral(", ")));
                    });
                }
            if (menu->actions().isEmpty()) menu->addAction(tr("The stack has no metal or via"))->setEnabled(false);
            pick->setMenu(menu);
            h->addWidget(edit, 1);
            h->addWidget(pick);
            connect(edit, &QLineEdit::editingFinished, this, [this, key, edit] { commit(key, edit->text().trimmed()); });
            a_editors.insert(key, edit);   // (the line, not the row: the tests type into it)
            return w;
        }
        connect(edit, &QLineEdit::editingFinished, this, [this, key, edit] { commit(key, edit->text()); });
        return edit;
    }
    case PropertyDef::Choice: {
        auto* box = new QComboBox(a_form);
        box->setObjectName(QStringLiteral("rfEdit_") + key);
        for (int i = 0; i < p.choices.size(); ++i) box->addItem(p.choiceLabels.value(i, p.choices[i]), p.choices[i]);
        box->setCurrentIndex(std::max(0, box->findData(textOf(node, key))));
        connect(box, &QComboBox::activated, this, [this, key, box](int) { commit(key, box->currentData().toString()); });
        return box;
    }
    case PropertyDef::Bool: {
        auto* check = new QCheckBox(a_form);
        check->setObjectName(QStringLiteral("rfEdit_") + key);
        check->setChecked(flagOf(node, key));
        connect(check, &QCheckBox::toggled, this, [this, key](bool on) { commit(key, on); });
        return check;
    }
    case PropertyDef::Integer: {
        auto* spin = new QSpinBox(a_form);
        spin->setObjectName(QStringLiteral("rfEdit_") + key);
        spin->setRange(0, 1000000);
        spin->setValue(integerOf(node, key));
        connect(spin, &QSpinBox::editingFinished, this, [this, key, spin] { commit(key, spin->value()); });
        return spin;
    }
    case PropertyDef::Rows: return rowsEditor(node, p);
    case PropertyDef::Objects: {
        // A list of names - a port's returns: typed, apart by commas, or
        // each of the model's terminals and other ports taken in or out from
        // its menu, the terminals first.
        auto* w = new QWidget(a_form);
        auto* h = new QHBoxLayout(w);
        h->setContentsMargins(0, 0, 0, 0);
        auto* edit = new QLineEdit(namesOf(node, key).join(QStringLiteral(", ")), w);
        edit->setObjectName(QStringLiteral("rfEdit_") + key);
        edit->setPlaceholderText(tr("terminals and ports, by name: T1, T2"));
        auto* pick = new QToolButton(w);
        pick->setText(QStringLiteral("…"));
        pick->setObjectName(QStringLiteral("rfPick_") + key);
        pick->setPopupMode(QToolButton::InstantPopup);
        auto* menu = new QMenu(pick);
        const QString self = portName(node);
        const QStringList chosen = namesOf(node, key);
        QList<QPair<QString, bool>> offered;   // (each name, and whether it is a port's)
        if (a_doc)
            for (const bool ports : {false, true})
                for (const Node& n : a_doc->model().ports().children) {
                    if (!n.enabled || portName(n) == self) continue;
                    const bool port = n.type == QLatin1String("rf_edge_port") || n.type == QLatin1String("rf_internal_port");
                    if (ports ? port : n.type == QLatin1String("rf_terminal")) offered << qMakePair(portName(n), port);
                }
        for (const auto& [name, port] : std::as_const(offered)) {
            QAction* a = menu->addAction(port ? tr("%1 (a port, in series)").arg(name) : name);
            a->setData(name);
            a->setCheckable(true);
            a->setChecked(chosen.contains(name));
            connect(a, &QAction::toggled, this, [this, key, name](bool on) {
                const Node* now = a_doc ? a_doc->model().find(a_shownTag) : nullptr;
                if (now == nullptr) return;
                QStringList list = namesOf(*now, key);
                if (on && !list.contains(name)) list << name;
                if (!on) list.removeAll(name);
                commit(key, QJsonArray::fromStringList(list));
            });
        }
        if (offered.isEmpty()) menu->addAction(tr("No terminal or other port to name: add a Terminal under Ports"))->setEnabled(false);
        pick->setMenu(menu);
        h->addWidget(edit, 1);
        h->addWidget(pick);
        connect(edit, &QLineEdit::editingFinished, this, [this, key, edit] {
            commit(key, QJsonArray::fromStringList(edit->text().split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts)));
        });
        a_editors.insert(key, edit);   // (the line, not the row: the tests type into it)
        return w;
    }
    case PropertyDef::File: {
        auto* w = new QWidget(a_form);
        auto* h = new QHBoxLayout(w);
        h->setContentsMargins(0, 0, 0, 0);
        auto* edit = new QLineEdit(textOf(node, key), w);
        edit->setObjectName(QStringLiteral("rfEdit_") + key);
        // (An export's file is written; the Layout's is read.)
        const NodeKind* nk = kindOf(node);
        const bool written = nk != nullptr && nk->group == QLatin1String("export");
        const QString writtenFilter = node.type == QLatin1String("rf_mp3d")   ? tr("3D multiphysics models (*.qfem3d)")
                                      : node.type == QLatin1String("rf_palace") ? tr("Palace configurations (*.json)")
                                      : node.type == QLatin1String("rf_gds")    ? tr("GDSII files (*.gds)")
                                      : node.type == QLatin1String("rf_dxf")  ? tr("DXF drawings (*.dxf)")
                                      : node.type == QLatin1String("rf_circuit")
                                          ? tr("Qucs-S parts (*.sch);;SPICE subcircuits (*.cir *.sp *.lib)")
                                          : tr("Touchstone files (*.s1p *.s2p *.s3p *.s4p)");
        // (The file it writes when none is named, by its own name.)
        const QString byDefault = written && a_doc ? QFileInfo(a_doc->exportPath(node.tag)).fileName() : QString();
        edit->setPlaceholderText(written ? (byDefault.isEmpty() ? tr("empty: model_%1 beside the model").arg(node.tag)
                                                                : tr("empty: %1 beside the model").arg(byDefault))
                                         : tr("a GDSII or OASIS layout, beside the model"));
        auto* browse = new QToolButton(w);
        browse->setText(QStringLiteral("…"));
        browse->setObjectName(QStringLiteral("rfBrowse_") + key);
        h->addWidget(edit, 1);
        h->addWidget(browse);
        connect(edit, &QLineEdit::editingFinished, this, [this, key, edit] { commit(key, edit->text().trimmed()); });
        connect(browse, &QToolButton::clicked, this, [this, key, edit, written, writtenFilter] {
            const QString model = a_doc ? a_doc->getDocName() : QString();
            const QDir dir = model.isEmpty() ? QDir(QucsSettings.QucsWorkDir) : QFileInfo(model).absoluteDir();
            const QString chosen =
                written ? QFileDialog::getSaveFileName(this, tr("Export to"), dir.absolutePath(), writtenFilter + tr(";;All files (*)"))
                        : QFileDialog::getOpenFileName(this, tr("A Layout"), dir.absolutePath(),
                                                       tr("Layouts (*.gds *.gds2 *.gdsii *.gds.gz *.oas *.oasis);;All files (*)"));
            if (chosen.isEmpty()) return;
            // Relative to the model, when it is saved: the two move together.
            const QString value = model.isEmpty() ? chosen : dir.relativeFilePath(chosen);
            edit->setText(value);
            commit(key, value);
        });
        a_editors.insert(key, edit);   // (the line, not the row)
        return w;
    }
    default: break;
    }
    return nullptr;
}

QWidget* RF25Panel::rowsEditor(const Node& node, const PropertyDef& p)
{
    const QString key = p.key;
    auto* w = new QWidget(a_form);
    auto* v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    auto* table = new QTableWidget(w);
    table->setObjectName(QStringLiteral("rfRows_") + key);
    const QStringList headers = p.choiceLabels.isEmpty() ? QStringList{QStringLiteral("1"), QStringLiteral("2")} : p.choiceLabels;
    const int columns = int(headers.size());
    table->setColumnCount(columns);
    table->setHorizontalHeaderLabels(headers);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setStretchLastSection(true);
    const QJsonArray rows = valueOf(node, key).toArray();
    table->setRowCount(int(rows.size()));
    for (int r = 0; r < rows.size(); ++r) {
        const QJsonArray cells = rows.at(r).toArray();
        for (int c = 0; c < columns; ++c) table->setItem(r, c, new QTableWidgetItem(cellText(cells.at(c))));
    }
    table->resizeColumnsToContents();
    table->setMinimumHeight(std::min(320, 30 + 26 * std::max(3, int(rows.size()) + 1)));
    v->addWidget(table);
    const auto collect = [table, columns] {
        QJsonArray out;
        for (int r = 0; r < table->rowCount(); ++r) {
            const auto cell = [&](int c) { return table->item(r, c) != nullptr ? table->item(r, c)->text().trimmed() : QString(); };
            bool empty = true;
            for (int c = 0; c < columns; ++c) empty = empty && cell(c).isEmpty();
            if (empty) continue;
            // (A row is built by appending: a braced list of one item is a
            // copy of that item to CI's older AppleClang, not a list of it.)
            QJsonArray row;
            for (int c = 0; c < columns; ++c) row.append(cell(c));
            out.append(row);
        }
        return out;
    };
    connect(table, &QTableWidget::itemChanged, this, [this, key, collect](QTableWidgetItem*) {
        a_focusKey = key;
        commit(key, collect(), tr("Change the Table"));
    });
    auto* buttons = new QHBoxLayout;
    auto* add = new QPushButton(tr("Add"), w);
    add->setObjectName(QStringLiteral("rfRowsAdd_") + key);
    auto* remove = new QPushButton(tr("Remove"), w);
    remove->setObjectName(QStringLiteral("rfRowsRemove_") + key);
    buttons->addWidget(add);
    buttons->addWidget(remove);
    buttons->addStretch(1);
    v->addLayout(buttons);
    const bool parameters = node.type == QLatin1String("rf_parameters");
    connect(add, &QPushButton::clicked, this, [this, key, collect, columns, parameters] {
        QJsonArray rows2 = collect();
        QJsonArray row;
        if (parameters) {
            // A name of its own, and a value to start from.
            QStringList taken;
            for (const QJsonValue& r : std::as_const(rows2)) taken << r.toArray().at(0).toString();
            QString name = QStringLiteral("p1");
            for (int i = 2; taken.contains(name); ++i) name = QStringLiteral("p%1").arg(i);
            row.append(name);
            row.append(QStringLiteral("1"));
        } else {
            for (int c = 0; c < columns; ++c) row.append(QString());
        }
        rows2.append(row);
        commit(key, rows2, tr("Add a Row"));
    });
    connect(remove, &QPushButton::clicked, this, [this, key, table, collect] {
        const int r = table->currentRow();
        if (r < 0) return;
        QJsonArray rows2 = collect();
        if (r < rows2.size()) rows2.removeAt(r);
        commit(key, rows2, tr("Remove a Row"));
    });
    return w;
}

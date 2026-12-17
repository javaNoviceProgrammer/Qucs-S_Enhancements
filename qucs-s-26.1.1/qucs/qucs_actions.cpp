/***************************************************************************
                               qucs_actions.cpp
                              -----------------
    begin                : Sat May 1 2004
    copyright            : (C) 2004 by Michael Margraf
    email                : michael.margraf@alumni.tu-berlin.de
 ***************************************************************************/

/* Copyright (C) 2014 Guilherme Brondani Torri <guitorri@gmail.com>        */

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

/*! \file qucs_actions.cpp
 *  \brief Actions implementation for the GUI menu items
 */

#include <QtCore>
#include <stdlib.h>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDesktopServices>
#include <QDockWidget>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QTextEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QMutableHashIterator>
#include <QProcess>
#include <QRegularExpressionValidator>
#include <QStatusBar>
#include <QTreeWidgetItem>

#include "components/equation.h"
#include "components/ground.h"
#include "components/subcirport.h"
#include "diagram.h"
#include "dialogs/aboutdialog.h"
#include "dialogs/findreplacedialog.h"
#include "findbar.h"
#include "dialogs/importdialog.h"
#include "dialogs/librarydialog.h"
#include "dialogs/loaddialog.h"
#include "dialogs/matchdialog.h"
#include "dialogs/searchdialog.h"
#include "main.h"
#include "misc.h"
#include "osdiselection.h"
#include "messagedock.h"
#include "erc.h"
#include <QSet>
#include <memory>
#include <algorithm>
#include "module.h"
#include "mouseactions.h"
#include "node.h"
#include "portsymbol.h"
#include "projectView.h"
#include "qucs.h"
#include "cursorvalues.h"
#include <QJsonArray>
#include <QJsonDocument>
#include "qucscontrol.h"
#include "paintings/buspainting.h"
#include "filebrowser.h"
#include "statusbar.h"
#include "schematic.h"
#include "spicecomponents/sp_nutmeg.h"
#include "textdoc.h"
#include "sheetdoc.h"
#include "zipdoc.h"
#include "layoutdoc.h"
#include "multiphysicsdoc.h"
#include "rf25doc.h"
#include "multiphysics3ddoc.h"
#include "imagedoc.h"
#include "pptxdoc.h"
#include "docxdoc.h"
#include "wire.h"
#include "wirelabel.h"

#include "extsimkernels/xyce.h"

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

// for editing component name on schematic
QRegularExpression Expr_CompProp;
QRegularExpressionValidator Val_CompProp(Expr_CompProp, 0);

// -----------------------------------------------------------------------
// This function is called from all toggle actions.
bool QucsApp::performToggleAction(bool on, QAction *Action,
                                  pToggleFunc Function, pMouseFunc MouseMove,
                                  pMouseFunc2 MousePress) {
  slotHideEdit(); // disable text edit of component property
  Schematic *Doc = currentSchematic();
  if (Doc == nullptr) { // a text document is current
    if (Action) {
      Action->blockSignals(true);
      Action->setChecked(false);
      Action->blockSignals(false);
    }
    return false;
  }

  // Perform toggle release clean up.
  if (!on) {
    MouseMoveAction = nullptr;
    MousePressAction = nullptr;
    MouseReleaseAction = nullptr;
    MouseDoubleClickAction = nullptr;
    activeAction = nullptr; // no action active

    // Return to select mode.
    slotEscape();
    return false;
  }
  // A tool picked to edit with (a wire, a part, a painting...) puts the
  // page's pen down: its drags are the tool's again.
  if (Action != select && Doc->penActive()) Doc->setPenActive(false);
  if (Action != select && Doc->rulerActive()) Doc->setRulerActive(false);

  do {
    if (Function)
      if ((Doc->*Function)()) {
        Action->blockSignals(true);
        Action->setChecked(false); // release toolbar button
        Action->blockSignals(false);
        Doc->viewport()->update();
        break;
      }

    if (activeAction) {
      activeAction->blockSignals(true); // do not call toggle slot
      activeAction->setChecked(false);  // set last toolbar button off
      activeAction->blockSignals(false);
    }
    activeAction = Action;

    MouseMoveAction = MouseMove;
    MousePressAction = MousePress;
    MouseReleaseAction = nullptr;
    MouseDoubleClickAction = nullptr;

  } while (false); // to perform "break"

  Doc->viewport()->update();
  if (a_status != nullptr)
    a_status->scheduleRefresh();   // the hint of the tool in hand
  return true;
}

// -----------------------------------------------------------------------
// Is called, when "set on grid" action is triggered.
void QucsApp::slotOnGrid(bool on) {
  performToggleAction(on, onGrid, &Schematic::elementsOnGrid,
                      &MouseActions::MMoveOnGrid, &MouseActions::MPressOnGrid);
}

// -----------------------------------------------------------------------
// Is called when the rotate toolbar button is pressed.
void QucsApp::slotEditRotate(bool on) {
  // If we're in paste mode or in move-mode, rotate moving elements instead of
  // schematic elements
  if (MouseMoveAction == &MouseActions::MMovePaste2 ||
      MouseMoveAction == &MouseActions::MMoveFree2) {
    editRotate->blockSignals(true);
    editRotate->setChecked(false);
    editRotate->blockSignals(false);

    Schematic *Doc = dynamic_cast<Schematic *>(DocumentTab->currentWidget());
    if (Doc != nullptr) {
      // enable painting in case we're in paste mode
      bool doPaint = MouseMoveAction == &MouseActions::MMovePaste2;
      view->rotateMovingElements(Doc, doPaint);
    }
    return;
  }
  performToggleAction(on, editRotate, &Schematic::rotateElements,
                      &MouseActions::MMoveRotate, &MouseActions::MPressRotate);
}

// -----------------------------------------------------------------------
// Is called when the mirror toolbar button is pressed.
void QucsApp::slotEditMirrorX(bool on) {
  // If we're in paste mode or move-mode, mirror moving elements instead of
  // schematic elements
  if (MouseMoveAction == &MouseActions::MMovePaste2 ||
      MouseMoveAction == &MouseActions::MMoveFree2) {
    editMirror->blockSignals(true);
    editMirror->setChecked(false);
    editMirror->blockSignals(false);

    Schematic *Doc = dynamic_cast<Schematic *>(DocumentTab->currentWidget());
    if (Doc != nullptr) {
      // enable painting in case we're in paste mode
      bool doPaint = MouseMoveAction == &MouseActions::MMovePaste2;
      view->mirrorXMovingElements(Doc, doPaint);
    }
    return;
  }
  performToggleAction(on, editMirror, &Schematic::mirrorXComponents,
                      &MouseActions::MMoveMirrorX,
                      &MouseActions::MPressMirrorX);
}

// -----------------------------------------------------------------------
// Is called when the mirror toolbar button is pressed.
void QucsApp::slotEditMirrorY(bool on) {
  // If we're in paste mode or move-mode, mirror moving elements instead of
  // schematic elements
  if (MouseMoveAction == &MouseActions::MMovePaste2 ||
      MouseMoveAction == &MouseActions::MMoveFree2) {
    editMirrorY->blockSignals(true);
    editMirrorY->setChecked(false);
    editMirrorY->blockSignals(false);

    Schematic *Doc = dynamic_cast<Schematic *>(DocumentTab->currentWidget());
    if (Doc != nullptr) {
      // enable painting in case we're in paste mode
      bool doPaint = MouseMoveAction == &MouseActions::MMovePaste2;
      view->mirrorYMovingElements(Doc, doPaint);
    }
    return;
  }
  performToggleAction(on, editMirrorY, &Schematic::mirrorYComponents,
                      &MouseActions::MMoveMirrorY,
                      &MouseActions::MPressMirrorY);
}

// -----------------------------------------------------------------------
// Is called when the activate/deactivate toolbar button is pressed.
// It also comments out the selected text on a text document
// \todo update the status or tooltip message
void QucsApp::slotEditActivate(bool on) {
  if (auto *Doc = qobject_cast<TextDoc *>(DocumentTab->currentWidget())) {
    // TODO Doc->clearParagraphBackground (Doc->tmpPosX);
    Doc->commentSelected();

    editActivate->blockSignals(true);
    editActivate->setChecked(false); // release toolbar button
    editActivate->blockSignals(false);
  } else
    performToggleAction(
        on, editActivate, &Schematic::activateSelectedComponents,
        &MouseActions::MMoveActivate, &MouseActions::MPressActivate);
}

// ------------------------------------------------------------------------
// Is called if "Delete"-Button is pressed.
void QucsApp::slotEditDelete(bool on) {
  if (auto *Doc = qobject_cast<TextDoc *>(DocumentTab->currentWidget())) {
    // (Not in a text one reads: a Markdown file's in Preview, hidden, lost
    // a character at each.)
    if (!Doc->isReadOnly()) {
      Doc->viewport()->setFocus();
      Doc->textCursor().deleteChar();
    }

    editDelete->blockSignals(true);
    editDelete->setChecked(false); // release toolbar button
    editDelete->blockSignals(false);
  } else
    performToggleAction(on, editDelete, &Schematic::deleteElements,
                        &MouseActions::MMoveDelete,
                        &MouseActions::MPressDelete);
}

// ------------------------------------------------------------------------
// Is called if "Strech (move w/wiring)"-Button is pressed.
void QucsApp::slotEditStretch(bool on) {
  Schematic *Doc = dynamic_cast<Schematic *>(DocumentTab->currentWidget());
  // if we were already on and  selection is empty
  // cancel action and return to select mode (and with no schematic in front)
  if (on && (Doc == nullptr || Doc->currentSelection().isEmpty())) {
    editStretch->blockSignals(true);
    editStretch->setChecked(false);
    editStretch->blockSignals(false);
    slotEscape();
    return;
  }

  performToggleAction(on, editStretch, nullptr, &MouseActions::MMoveMoving,
                      nullptr);
}

// ------------------------------------------------------------------------
// Is called if "Move (w/o wiring)"-Button is pressed.
void QucsApp::slotEditMove(bool on) {
  Schematic *Doc = dynamic_cast<Schematic *>(DocumentTab->currentWidget());
  // if we were already on and selection is empty
  // cancel action and return to select mode (and with no schematic in front)
  if (on && (Doc == nullptr || Doc->currentSelection().isEmpty())) {
    editMove->blockSignals(true);
    editMove->setChecked(false);
    editMove->blockSignals(false);
    slotEscape();
    return;
  }

  performToggleAction(on, editMove, nullptr, &MouseActions::MMoveFree, nullptr);
}

// -----------------------------------------------------------------------
// Is called if "Wire"-Button is pressed.
void QucsApp::slotSetWire(bool on) {
  performToggleAction(on, insWire, 0, &MouseActions::MMoveWire1,
                      &MouseActions::MPressWire1);
}

// -----------------------------------------------------------------------
void QucsApp::slotInsertLabel(bool on) {
  performToggleAction(on, insLabel, 0, &MouseActions::MMoveLabel,
                      &MouseActions::MPressLabel);
}

// -----------------------------------------------------------------------
void QucsApp::slotSetMarker(bool on) {
  performToggleAction(on, setMarker, 0, &MouseActions::MMoveMarker,
                      &MouseActions::MPressMarker);
}

// -----------------------------------------------------------------------
// Cross-probing: a click puts a net's voltage, a pin's current or a part's
// power into a diagram (probe.h).
void QucsApp::slotProbe(bool on) {
  performToggleAction(on, probeAction, 0, &MouseActions::MMoveProbe,
                      &MouseActions::MPressProbe);
}

void QucsApp::slotColourWires(bool on) {
  QucsSettings.ColourWires = on;
  saveApplSettings();
  for (QucsDoc *doc : allDocuments())
    if (auto *sch = dynamic_cast<Schematic *>(doc)) sch->viewport()->update();
}

void QucsApp::slotImportLTspice() {
  const QString file = QFileDialog::getOpenFileName(this, tr("Import LTspice Schematic"), QucsSettings.qucsWorkspaceDir.absolutePath(),
                                                    tr("LTspice schematics (*.asc);;All files (*)"));
  if (file.isEmpty()) return;
  auto *control = findChild<QucsControl *>();
  if (control == nullptr) return;
  const QJsonObject result = control->callNow(QStringLiteral("import_netlist"), {{QStringLiteral("file"), file}}, 120000);
  if (result.value(QStringLiteral("isError")).toBool()) {
    QMessageBox::warning(this, tr("Import LTspice Schematic"), QucsControl::textOf(result));
    return;
  }
  // What was left out or changed, said.
  const QJsonObject answer = QJsonDocument::fromJson(QucsControl::textOf(result).toUtf8()).object();
  QStringList said;
  for (const QJsonValue &v : answer.value(QStringLiteral("LTspice")).toArray()) said << v.toString();
  if (said.size() > 1)
    QMessageBox::information(this, tr("Import LTspice Schematic"), said.join(QStringLiteral("\n")));
  else if (!said.isEmpty())
    statusBar()->showMessage(said.first(), 8000);
}

void QucsApp::slotImportLumerical() {
  const QString file = QFileDialog::getOpenFileName(this, tr("Import Lumerical™ Project"), QucsSettings.qucsWorkspaceDir.absolutePath(),
                                                    tr("Lumerical projects and scripts (*.ldev *.lms *.lsf);;All files (*)"));
  if (file.isEmpty()) return;
  auto *control = findChild<QucsControl *>();
  if (control == nullptr) return;
  const QFileInfo info(file);
  const QString model = info.dir().filePath(info.completeBaseName() + QStringLiteral(".qfem"));
  bool replace = false;
  if (QFileInfo::exists(model)) {
    if (QMessageBox::question(this, tr("Import Lumerical™ Project"), tr("%1 is there already: write over it?").arg(QDir::toNativeSeparators(model)))
        != QMessageBox::Yes)
      return;
    replace = true;
  }
  const QJsonObject result = control->callNow(QStringLiteral("fem_model"),
                                              {{QStringLiteral("action"), QStringLiteral("import")}, {QStringLiteral("path"), file},
                                               {QStringLiteral("replace"), replace}},
                                              120000);
  if (result.value(QStringLiteral("isError")).toBool()) {
    QMessageBox::warning(this, tr("Import Lumerical™ Project"), QucsControl::textOf(result));
    return;
  }
  // What was read and how it was taken, said.
  const QJsonObject answer = QJsonDocument::fromJson(QucsControl::textOf(result).toUtf8()).object();
  QStringList said;
  for (const QJsonValue &v : answer.value(QStringLiteral("read")).toArray()) said << v.toString();
  if (!said.isEmpty()) QMessageBox::information(this, tr("Import Lumerical™ Project"), said.join(QStringLiteral("\n\n")));
}

void QucsApp::slotInsertBus() {
  if (currentSchematic() == nullptr) return;
  // As a painting chosen from the list is: drawn from where it is clicked.
  slotHideEdit();
  if (view->selElem != nullptr) delete view->selElem;
  CompComps->clearSelection();
  if (activeAction) {
    activeAction->blockSignals(true);
    activeAction->setChecked(false);
    activeAction->blockSignals(false);
  }
  activeAction = nullptr;
  view->selElem = new BusPainting();
  MouseMoveAction = &MouseActions::MMoveElement;
  MousePressAction = &MouseActions::MPressElement;
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;
  a_status->scheduleRefresh();
}

void QucsApp::slotCursorValues(bool on) {
  Schematic *sch = currentSchematic();
  if (sch == nullptr) {
    updateCursorValuesAction();
    return;
  }
  sch->showCursorValues(on);
  sch->viewport()->update();
  if (!on) return;
  // Said when there is nothing to show (yet): no marker, no run, no net.
  const qucs_s::cursor::Reading reading = qucs_s::cursor::at(sch, qucs_s::cursor::source(sch));
  if (!reading.error.isEmpty())
    statusBar()->showMessage(tr("Values at the Marker: %1").arg(reading.error), 8000);
  else if (reading.values.isEmpty())
    statusBar()->showMessage(tr("Values at the Marker: no net is named (a wire label names one)"), 8000);
}

void QucsApp::updateCursorValuesAction() {
  if (cursorValuesAction == nullptr) return;
  const Schematic *sch = currentSchematic();
  const QSignalBlocker block(cursorValuesAction);
  cursorValuesAction->setEnabled(sch != nullptr);
  cursorValuesAction->setChecked(sch != nullptr && sch->cursorValuesShown());
}

// -----------------------------------------------------------------------
// Toolbar button to update the diagram limits using the mouse - aka zooming.
void QucsApp::slotSetDiagramLimits(bool on) {
  performToggleAction(on, setDiagramLimits, 0, &MouseActions::MMoveSetLimits,
                      &MouseActions::MPressSetLimits);
}

// -----------------------------------------------------------------------
// Context menu option to reset the diagram limits to defaults.
void QucsApp::slotResetDiagramLimits() {
  Schematic *Doc = currentSchematic();
  view->dropStaleElements(Doc);
  if (Doc && view->focusElement && view->focusElement->Type == isDiagram) {
    Diagram *diagram = dynamic_cast<Diagram *>(view->focusElement);

    diagram->xAxis.autoScale = true;
    diagram->yAxis.autoScale = true;
    diagram->zAxis.autoScale = true;

    diagram->updateGraphData();

    Doc->setChanged(true, true);
    Doc->viewport()->update();
  }

  // Return to select mode (in case SetDiagramLimits is still selected).
  slotEscape();
}

// -----------------------------------------------------------------------
// Is called, when "show grid" action is triggered.
void QucsApp::slotShowGrid() {
  // A layout's grid: every layout tab's alike.
  if (auto *layout = qobject_cast<LayoutDoc *>(DocumentTab->currentWidget())) {
    layout->setGridShown(!layout->view()->gridShown());
    return;
  }
  // The settings show or hide the grid of every schematic: the action
  // turns that over (and the files stay as they are).
  if (QucsSettings.GridMode != 0) {
    QucsSettings.GridMode = QucsSettings.GridMode == 1 ? 2 : 1;
    saveApplSettings();
    applyGridSetting();
    return;
  }
  Schematic *schematic = currentSchematic();
  if (schematic != nullptr) {
    schematic->setGridOn(!schematic->getGridOn());
    schematic->setChanged(true);
    schematic->viewport()->repaint();
  }
  updateGridAction();
}

// -----------------------------------------------------------------------
// Is called, when "move component text" action is triggered.
void QucsApp::slotMoveText(bool on) {
  performToggleAction(on, moveText, 0, &MouseActions::MMoveMoveTextB,
                      &MouseActions::MPressMoveText);
}

// -----------------------------------------------------------------------
// Is called, when "Zoom in" action is triggered: a step at once, about the
// middle of the view, as Zoom Out's. On a schematic or a data display by two,
// so that one undoes the other, as the status bar's Zoom In does.
void QucsApp::slotZoomIn() {
  slotHideEdit(); // disable text edit of component property
  QWidget *w = DocumentTab->currentWidget();
  if (QucsDoc *doc = docIn(w)) doc->zoomBy(schematicIn(w) != nullptr ? 2.0f : 1.5f);
}

void QucsApp::slotEscape() {
  // The page's pen put down (the stroke being drawn let go).
  if (Schematic *doc = currentSchematic(); doc != nullptr && doc->penActive()) {
    doc->setPenActive(false);
    return;
  }
  // The ruler: the one being drawn taken away, else the rulers, else the
  // ruler put down.
  if (Schematic *doc = currentSchematic(); doc != nullptr && doc->rulerEscape()) return;
  // A move made with the cursor keys is taken back (#1525).
  if (Schematic *doc = currentSchematic()) {
    if (doc->cancelKeyboardMove()) {
      doc->viewport()->update();
      return;
    }
  }
  select->setChecked(true);
  slotSearchClear();
}

// -----------------------------------------------------------------------
// Is called when the select toolbar button is pressed.
void QucsApp::slotSelect(bool on) {
  QWidget *w = DocumentTab->currentWidget();
  if (isTextDocument(w) || isPdfDocument(w) || isSheetDocument(w) || isArchiveDocument(w) || isLayoutDocument(w)
      || isImageDocument(w) || isMultiphysicsDocument(w) || isRf25Document(w) || isMultiphysics3DDocument(w)
      || isPresentationDocument(w) || isWordDocument(w)) {
    if (auto *text = qobject_cast<TextDoc *>(w)) text->viewport()->setFocus();
    else w->setFocus();
    select->blockSignals(true);
    select->setChecked(true);
    select->blockSignals(false);
    return;
  }

  // goto to insertWire mode if ESC pressed during wiring
  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (MouseMoveAction == &MouseActions::MMoveWire2) {
    MouseMoveAction = &MouseActions::MMoveWire1;
    MousePressAction = &MouseActions::MPressWire1;
    Doc->viewport()->update();

    select->blockSignals(true);
    select->setChecked(false);
    select->blockSignals(false);

    // Clear wiring modes hint if any
    statusBar()->clearMessage();
    return;
  }

  if (performToggleAction(on, select, 0, 0, &MouseActions::MPressSelect)) {
    MouseReleaseAction = &MouseActions::MReleaseSelect;
    MouseDoubleClickAction = &MouseActions::MDoubleClickSelect;
  }
}

// --------------------------------------------------------------------
void QucsApp::slotEditCut() {
  statusBar()->showMessage(tr("Cutting selection..."));
  slotHideEdit(); // disable text edit of component property

  QWidget *Doc = DocumentTab->currentWidget();
  if (isTextDocument(Doc)) {
    ((TextDoc *)Doc)->cut();
  } else if (auto *sheet = qobject_cast<SheetDoc *>(Doc)) {
    sheet->cut();
  } else if (Schematic *sch = schematicIn(Doc)) {
    sch->cut();
  }   // nothing to cut from a PDF document

  statusBar()->clearMessage();
}

// --------------------------------------------------------------------
void QucsApp::slotEditCopy() {
  // Text chosen where the keyboard's focus is - the Claude Code dock's
  // conversation, a log, a preview, a field (Edit > Copy from the menu; the
  // key is the text's own there).
  QWidget *focus = QApplication::focusWidget();
  if (auto *text = qobject_cast<QTextEdit *>(focus); text != nullptr && text->textCursor().hasSelection()) {
    text->copy();
    return;
  }
  if (auto *text = qobject_cast<QPlainTextEdit *>(focus); text != nullptr && text->textCursor().hasSelection()) {
    text->copy();
    return;
  }
  if (auto *field = qobject_cast<QLineEdit *>(focus); field != nullptr && field->hasSelectedText()) {
    field->copy();
    return;
  }
  if (auto *label = qobject_cast<QLabel *>(focus); label != nullptr && label->hasSelectedText()) {
    QApplication::clipboard()->setText(label->selectedText());
    return;
  }
  // The File Browser's entries chosen, while it has the focus (as the
  // Finder's Edit > Copy).
  if (fileBrowser != nullptr && fileBrowser->hasEditFocus()) {
    fileBrowser->copyChosen();
    return;
  }
  statusBar()->showMessage(tr("Copying selection to clipboard..."));

  QWidget *Doc = DocumentTab->currentWidget();
  if (isTextDocument(Doc)) {
    ((TextDoc *)Doc)->copy();
  } else if (isPdfDocument(Doc)) {
    QMetaObject::invokeMethod(Doc, "copySelection");   // the text selected
  } else if (auto *layout = qobject_cast<LayoutDoc *>(Doc)) {
    layout->copySelection();   // the shape selected, the ruler, or the view
  } else if (auto *sheet = qobject_cast<SheetDoc *>(Doc)) {
    sheet->copy();
  } else if (auto *image = qobject_cast<ImageDoc *>(Doc)) {
    image->copyImage();   // the selection, or the whole picture
  } else if (auto *deck = qobject_cast<PptxDoc *>(Doc)) {
    deck->copySlide();   // the slide in sight, as a picture
  } else if (auto *word = qobject_cast<DocxDoc *>(Doc)) {
    word->copyPage();   // the page in sight, as a picture
  } else if (auto *model = qobject_cast<MultiphysicsDoc *>(Doc)) {
    QApplication::clipboard()->setImage(model->view()->picture());   // the Graphics view
  } else if (auto *rf25 = qobject_cast<RF25Doc *>(Doc)) {
    QApplication::clipboard()->setImage(rf25->view()->picture());   // the layout as it is drawn
  } else if (auto *model3 = qobject_cast<Multiphysics3DDoc *>(Doc)) {
    QApplication::clipboard()->setImage(model3->view()->picture());   // the 3D view
  } else if (Schematic *sch = schematicIn(Doc)) {
    sch->copy();
  }

  statusBar()->clearMessage();
}

// -----------------------------------------------------------------------
void QucsApp::slotEditPaste(bool on) {
  // The files copied, into the File Browser while it has the focus.
  if (fileBrowser != nullptr && fileBrowser->hasEditFocus()) {
    fileBrowser->pasteChosen();
    editPaste->blockSignals(true);
    editPaste->setChecked(false);
    editPaste->blockSignals(false);
    return;
  }
  // get the current document
  QWidget *Doc = DocumentTab->currentWidget();

  // Nothing is pasted into a PDF document, a layout or a picture.
  if (Doc == nullptr || isPdfDocument(Doc) || isLayoutDocument(Doc) || isImageDocument(Doc) || isMultiphysicsDocument(Doc)
      || isRf25Document(Doc) || isMultiphysics3DDocument(Doc) || isPresentationDocument(Doc) || isWordDocument(Doc)) {
    editPaste->blockSignals(true);
    editPaste->setChecked(false);
    editPaste->blockSignals(false);
    return;
  }
  // An archive: the files on the clipboard added.
  if (auto *zip = qobject_cast<ZipDoc *>(Doc)) {
    zip->paste();
    editPaste->blockSignals(true);
    editPaste->setChecked(false);
    editPaste->blockSignals(false);
    return;
  }
  // A spreadsheet: the clipboard's cells from the one in front.
  if (auto *sheet = qobject_cast<SheetDoc *>(Doc)) {
    sheet->paste();
    editPaste->blockSignals(true);
    editPaste->setChecked(false);
    editPaste->blockSignals(false);
    return;
  }
  // if the current document is a text document paste in
  // the contents of the clipboard as text
  if (isTextDocument(Doc)) {
    ((TextDoc *)Doc)->paste();

    editPaste->blockSignals(true);
    editPaste->setChecked(false); // release toolbar button
    editPaste->blockSignals(false);
    return;
  } else {
    // if it's not a text doc, prevent the user from editing
    // while we perform the paste operation
    slotHideEdit();

    if (!on) {
      MouseMoveAction = nullptr;
      MousePressAction = nullptr;
      MouseReleaseAction = nullptr;
      MouseDoubleClickAction = nullptr;
      activeAction = nullptr; // no action active
      return;
    }

    if (!view->pasteElements(schematicIn(Doc))) {
      editPaste->blockSignals(true); // do not call toggle slot
      editPaste->setChecked(false);  // set toolbar button off
      editPaste->blockSignals(false);
      return; // if clipboard empty
    }

    if (activeAction) {
      activeAction->blockSignals(true); // do not call toggle slot
      activeAction->setChecked(false);  // set last toolbar button off
      activeAction->blockSignals(false);
    }
    activeAction = editPaste;

    MouseMoveAction = &MouseActions::MMovePaste;
    view->movingState = {};
    MousePressAction = nullptr;
    MouseReleaseAction = nullptr;
    MouseDoubleClickAction = nullptr;
  }
}

// -----------------------------------------------------------------------
void QucsApp::slotInsertEntity() {
  auto *Doc = qobject_cast<TextDoc *>(DocumentTab->currentWidget());
  if (Doc == nullptr) return;   // a schematic in front: no VHDL entity to insert
  Doc->viewport()->setFocus();
  // TODO Doc->clearParagraphBackground (Doc->tmpPosX);
  Doc->insertSkeleton();

  // int x, y;
  // Doc->getCursorPosition (&x, &y);
  // x = Doc->textCursor().blockNumber();
  // y = Doc->textCursor().columnNumber();
  Doc->slotCursorPosChanged();
}

// -----------------------------------------------------------------------
// Is called when the mouse is clicked upon the equation toolbar button.
void QucsApp::slotInsertEquation(bool on) {
  slotHideEdit(); // disable text edit of component property
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;

  if (!on) {
    MouseMoveAction = nullptr;
    MousePressAction = nullptr;
    activeAction = nullptr; // no action active
    return;
  }
  if (activeAction) {
    activeAction->blockSignals(true); // do not call toggle slot
    activeAction->setChecked(false);  // set last toolbar button off
    activeAction->blockSignals(false);
  }
  activeAction = insEquation;

  if (view->selElem)
    delete view->selElem; // delete previously selected component

  if (QucsSettings.DefaultSimulator == spicecompat::simNgspice) {
    view->selElem = new NutmegEquation();
  } else {
    view->selElem = new Equation();
  }

  MouseMoveAction = &MouseActions::MMoveElement;
  MousePressAction = &MouseActions::MPressElement;
  a_status->scheduleRefresh();   // the hint: click to place it
}

// -----------------------------------------------------------------------
// Is called when the mouse is clicked upon the ground toolbar button.
void QucsApp::slotInsertGround(bool on) {
  slotHideEdit(); // disable text edit of component property
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;

  if (!on) {
    MouseMoveAction = nullptr;
    MousePressAction = nullptr;
    activeAction = nullptr; // no action active
    return;
  }
  if (activeAction) {
    activeAction->blockSignals(true); // do not call toggle slot
    activeAction->setChecked(false);  // set last toolbar button off
    activeAction->blockSignals(false);
  }
  activeAction = insGround;

  if (view->selElem)
    delete view->selElem; // delete previously selected component

  view->selElem = new Ground();

  MouseMoveAction = &MouseActions::MMoveElement;
  MousePressAction = &MouseActions::MPressElement;
  a_status->scheduleRefresh();   // the hint: click to place it
}

// -----------------------------------------------------------------------
// Is called when the mouse is clicked upon the port toolbar button.
void QucsApp::slotInsertPort(bool on) {
  slotHideEdit(); // disable text edit of component property
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;

  if (!on) {
    MouseMoveAction = nullptr;
    MousePressAction = nullptr;
    activeAction = nullptr; // no action active
    return;
  }
  if (activeAction) {
    activeAction->blockSignals(true); // do not call toggle slot
    activeAction->setChecked(false);  // set last toolbar button off
    activeAction->blockSignals(false);
  }
  activeAction = insPort;

  if (view->selElem)
    delete view->selElem; // delete previously selected component

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (Doc->getSymbolMode()) {
    view->selElem = new PortSymbol();
  } else {
    view->selElem = new SubCirPort();
  }

  MouseMoveAction = &MouseActions::MMoveElement;
  MousePressAction = &MouseActions::MPressElement;
  a_status->scheduleRefresh();   // the hint: click to place it
}

// --------------------------------------------------------------
// Is called, when "Undo"-Button is pressed.
void QucsApp::slotEditUndo() {
  if (auto *sheet = qobject_cast<SheetDoc *>(DocumentTab->currentWidget())) {
    sheet->undo();
    return;
  }
  if (auto *model = qobject_cast<MultiphysicsDoc *>(DocumentTab->currentWidget())) {
    model->undo();
    return;
  }
  if (auto *rf25 = qobject_cast<RF25Doc *>(DocumentTab->currentWidget())) {
    rf25->undo();
    return;
  }
  if (auto *model3 = qobject_cast<Multiphysics3DDoc *>(DocumentTab->currentWidget())) {
    model3->undo();
    return;
  }
  if (auto *zip = qobject_cast<ZipDoc *>(DocumentTab->currentWidget())) {
    zip->undo();
    return;
  }
  if (TextDoc *Text = qobject_cast<TextDoc *>(DocumentTab->currentWidget())) {
    Text->viewport()->setFocus();
    Text->undo();
    return;
  }
  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;

  // The pen up on a data display's page: its last stroke taken back, not
  // the page's last edit.
  if (Doc->penActive()) {
    Doc->undoDrawing();
    return;
  }

  slotHideEdit(); // disable text edit of component property

  Doc->undo();
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Undo"-Button is pressed.
void QucsApp::slotEditRedo() {
  if (auto *sheet = qobject_cast<SheetDoc *>(DocumentTab->currentWidget())) {
    sheet->redo();
    return;
  }
  if (auto *model = qobject_cast<MultiphysicsDoc *>(DocumentTab->currentWidget())) {
    model->redo();
    return;
  }
  if (auto *rf25 = qobject_cast<RF25Doc *>(DocumentTab->currentWidget())) {
    rf25->redo();
    return;
  }
  if (auto *model3 = qobject_cast<Multiphysics3DDoc *>(DocumentTab->currentWidget())) {
    model3->redo();
    return;
  }
  if (auto *zip = qobject_cast<ZipDoc *>(DocumentTab->currentWidget())) {
    zip->redo();
    return;
  }
  if (TextDoc *Text = qobject_cast<TextDoc *>(DocumentTab->currentWidget())) {
    Text->viewport()->setFocus();
    Text->redo();
    return;
  }
  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;

  slotHideEdit(); // disable text edit of component property

  Doc->redo();
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Align top" action is triggered.
void QucsApp::slotAlignTop() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (!Doc->aligning(0))
    QMessageBox::information(this, tr("Info"),
                             tr("At least two elements must be selected !"));
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Align bottom" action is triggered.
void QucsApp::slotAlignBottom() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (!Doc->aligning(1))
    QMessageBox::information(this, tr("Info"),
                             tr("At least two elements must be selected !"));
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Align left" action is triggered.
void QucsApp::slotAlignLeft() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (!Doc->aligning(2))
    QMessageBox::information(this, tr("Info"),
                             tr("At least two elements must be selected !"));
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Align right" action is triggered.
void QucsApp::slotAlignRight() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (!Doc->aligning(3))
    QMessageBox::information(this, tr("Info"),
                             tr("At least two elements must be selected !"));
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Distribute horizontally" action is triggered.
void QucsApp::slotDistribHoriz() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  Doc->distributeHorizontal();
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Distribute vertically" action is triggered.
void QucsApp::slotDistribVert() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  Doc->distributeVertical();
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Center horizontally" action is triggered.
void QucsApp::slotCenterHorizontal() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (!Doc->aligning(4))
    QMessageBox::information(this, tr("Info"),
                             tr("At least two elements must be selected !"));
  Doc->viewport()->update();
}

// --------------------------------------------------------------
// Is called, when "Center vertically" action is triggered.
void QucsApp::slotCenterVertical() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  if (!Doc->aligning(5))
    QMessageBox::information(this, tr("Info"),
                             tr("At least two elements must be selected !"));
  Doc->viewport()->update();
}

// ---------------------------------------------------------------------
// Is called when the "select all" action is triggered.
void QucsApp::slotSelectAll() {
  // Text one reads with the keyboard's focus: all of it (Edit > Select All
  // from the menu; the key is the text's own there).
  QWidget *focus = QApplication::focusWidget();
  if (misc::isReadOnlyText(focus)) {
    if (auto *text = qobject_cast<QTextEdit *>(focus)) {
      text->selectAll();
      return;
    }
    if (auto *text = qobject_cast<QPlainTextEdit *>(focus)) {
      text->selectAll();
      return;
    }
  }
  slotHideEdit(); // disable text edit of component property

  QWidget *Doc = DocumentTab->currentWidget();
  if (isTextDocument(Doc)) {
    ((TextDoc *)Doc)->viewport()->setFocus();
    //((TextDoc*)Doc)->selectAll(true);
    ((TextDoc *)Doc)->selectAll();
  } else if (isPdfDocument(Doc)) {
    QMetaObject::invokeMethod(Doc, "selectAll");   // the page's text
  } else if (auto *sheet = qobject_cast<SheetDoc *>(Doc)) {
    sheet->selectAll();
  } else if (auto *zip = qobject_cast<ZipDoc *>(Doc)) {
    zip->selectAll();
  } else if (auto *image = qobject_cast<ImageDoc *>(Doc)) {
    image->selectAll();   // the whole picture
  } else if (Schematic *sch = schematicIn(Doc)) {
    auto selectionRect = sch->allBoundingRect().marginsAdded(QMargins{1, 1, 1, 1});
    sch->selectElements(selectionRect, true, false);
    sch->viewport()->update();
  }
}

// ---------------------------------------------------------------------
// Is called when the "select markers" action is triggered.
void QucsApp::slotSelectMarker() {
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  Doc->selectMarkers();
  Doc->viewport()->update();
}

extern QString lastDirOpenSave; // to remember last directory and file

// ------------------------------------------------------------------------
// Is called by slotShowLastMsg(), by slotShowLastNetlist() and from the
// component edit dialog.
void QucsApp::editFile(const QString &File, bool reloadFile) {
  if ((QucsSettings.Editor.toLower() == "qucs") ||
      QucsSettings.Editor.isEmpty()) {
    // The Editor is 'qucs' or empty, open a net document tab
    if (File.isEmpty()) {
      QucsApp::slotTextNew();
    } else {
      slotHideEdit(); // disable text edit of component property

      statusBar()->showMessage(tr("Opening file..."));

      QFileInfo finfo(File);

      if (!finfo.exists())
        statusBar()->showMessage(tr("Opening aborted, file not found."), 2000);
      else {
        gotoPage(File, reloadFile);
        lastDirOpenSave = File; // remember last directory and file
        statusBar()->clearMessage();
      }
    }
  } else {
    // use an external editor
    QString prog;
    QStringList args;

    if (QucsSettings.Editor.toLower().contains("qucsedit")) {

#if defined(_WIN32) || defined(__MINGW32__)
      prog = QUCS_NAME "edit.exe";
#elif __APPLE__
      prog = "qucsedit.app/Contents/MacOS/qucsedit";
#else
      prog = "qucsedit";
#endif

      QFileInfo editor(QucsSettings.QucsatorDir + prog);
      prog = QDir::toNativeSeparators(editor.canonicalFilePath());
    } else { // user defined editor
      QFileInfo editor(QucsSettings.Editor);
      prog = QDir::toNativeSeparators(editor.canonicalFilePath());
    }

    if (!File.isEmpty()) {
      args << File;
    }

    QProcess *QucsEditor = new QProcess();
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("PATH", env.value("PATH"));
    QucsEditor->setProcessEnvironment(env);

    qDebug() << "Command: " << prog << args.join(" ");

    QucsEditor->start(prog, args);

    if (!QucsEditor->waitForStarted(1000)) {
      QMessageBox::critical(this, tr("Error"),
                            tr("Cannot start text editor! \n\n%1").arg(prog));
      delete QucsEditor;
      return;
    }
    qDebug() << QucsEditor->readAllStandardError();

    // to kill it before qucs ends
    connect(this, SIGNAL(signalKillEmAll()), QucsEditor, SLOT(kill()));
  }
}

// ------------------------------------------------------------------------
QString QucsApp::currentScratchDir() const {
  if (Schematic *sch = schematicIn(DocumentTab->currentWidget()))
    return misc::scratchDirFor(sch->getDocName());
  return misc::scratchDirFor(a_lastSimulatedDoc);
}

// ------------------------------------------------------------------------
int QucsApp::checkSchematic(Schematic *doc, bool always) {
  if (doc == nullptr) return 0;
  const QList<qucs_s::erc::Issue> issues = qucs_s::erc::check(doc);
  const int errors = qucs_s::erc::errorCount(issues);
  messageDock->showProblems(doc, issues, always || errors > 0);
  return errors;
}

void QucsApp::slotCheckSchematic() {
  Schematic *doc = currentSchematic();
  if (doc == nullptr) {
    QMessageBox::information(this, tr("Check Schematic"), tr("Not a schematic tab!"));
    return;
  }
  checkSchematic(doc, true);
}

void QucsApp::slotCheckHierarchy() {
  Schematic *doc = currentSchematic();
  if (doc == nullptr) {
    QMessageBox::information(this, tr("Check Schematic"), tr("Not a schematic tab!"));
    return;
  }
  checkHierarchy(doc, true);
}

void QucsApp::checkHierarchy(Schematic *doc, bool raise) {
  QList<qucs_s::erc::Issue> all = qucs_s::erc::check(doc);
  // An open document as it is (unsaved changes included), the others
  // read from disk and dropped again.
  const auto open = [this](const QString &file) { return dynamic_cast<Schematic *>(findDoc(file)); };
  for (const qucs_s::erc::SubcircuitFindings &sub : qucs_s::erc::checkSubcircuits(doc, open))
    all += sub.issues;
  // Errors first, whichever file they are in.
  std::stable_sort(all.begin(), all.end(), [](const qucs_s::erc::Issue &a, const qucs_s::erc::Issue &b) {
    return a.severity == qucs_s::erc::Severity::Error && b.severity != qucs_s::erc::Severity::Error;
  });
  messageDock->showProblems(doc, all, raise, true);
}

void QucsApp::recheckProblems() {
  if (Schematic *doc = messageDock->problemsDocument()) {
    if (messageDock->problemsOfHierarchy())
      checkHierarchy(doc, false);
    else
      messageDock->showProblems(doc, qucs_s::erc::check(doc), false);
  }
  if (a_status != nullptr)
    a_status->refresh();
}

void QucsApp::slotLocateProblem(int index) {
  Schematic *doc = messageDock->problemsDocument();
  const QList<qucs_s::erc::Issue> &issues = messageDock->issues();
  if (doc == nullptr || index < 0 || index >= issues.size()) return;
  const qucs_s::erc::Issue &issue = issues.at(index);
  // An issue of a subcircuit: open that file (a tab it already has, or a
  // new one) and look there.
  if (!issue.file.isEmpty() && issue.file != doc->getDocName()) {
    if (!gotoPage(issue.file)) return;
    doc = currentSchematic();
    if (doc == nullptr) return;
  }
  // The document in front, the component selected, the place in the middle.
  showDocument(doc);
  doc->deselectElements(nullptr);
  if (!issue.component.isEmpty()) {
    // The one at the place, when the name is not unique (that being the problem).
    Component *chosen = nullptr;
    for (Component *c : doc->a_DocComps)
      if (c->Name == issue.component && (chosen == nullptr || QPoint(c->cx, c->cy) == issue.where)) chosen = c;
    if (chosen != nullptr) chosen->isSelected = true;
  } else if (!issue.ref.isEmpty()) {
    // A part without a name (a ground): by its ref.
    const QHash<const Component *, QString> refs = qucs_s::erc::refs(doc);
    for (Component *c : doc->a_DocComps)
      if (refs.value(c) == issue.ref) c->isSelected = true;
  }
  doc->centerOn(issue.where);
  doc->viewport()->update();
}

void QucsApp::slotShowOperatingPointComponent(const QString &component) {
  Schematic *doc = messageDock->operatingPointDocument();
  if (doc == nullptr) return;
  showDocument(doc);
  doc->deselectElements(nullptr);
  for (Component *c : doc->a_DocComps)
    if (c->Name == component) {
      c->isSelected = true;
      doc->centerOn(QPoint(c->cx, c->cy));
      break;
    }
  doc->viewport()->update();
}

// ------------------------------------------------------------------------
// Is called to show the output messages of the last simulation.
void QucsApp::slotShowLastMsg() {
  editFile(QDir::toNativeSeparators(currentScratchDir() + "/log.txt"), /*reloadFile=*/true);
}

// ------------------------------------------------------------------------
// Is called to show the netlist of the last simulation.
void QucsApp::slotShowLastNetlist() {
  QStringList netlists;
  QStringList sim_lst;

  QWidget *w = DocumentTab->currentWidget();

  if (QucsSettings.DefaultSimulator == spicecompat::simXyce) {
    if (schematicIn(w) == nullptr) {
      QMessageBox::information(this, tr("Show netlist"),
                               tr("Not a schematic tab!"));
      return;
    } else {
      Schematic *sch = schematicIn(w);
      Xyce *xyce = new Xyce(sch, this);
      xyce->determineUsedSimulations(&sim_lst);
      delete xyce;
    }
  }

  switch (QucsSettings.DefaultSimulator) {
  case spicecompat::simQucsator:
    netlists.append(QucsSettings.tempFilesDir.filePath("netlist.txt"));
    break;
  case spicecompat::simNgspice:
  case spicecompat::simSpiceOpus:
    netlists.append(
        QDir::toNativeSeparators(currentScratchDir() + "/spice4qucs.cir"));
    break;
  case spicecompat::simXyce: // Xyce generates one netlist for every simulation
    for (const auto &sim : sim_lst) {
      netlists.append(QDir::toNativeSeparators(currentScratchDir() +
                                               "/spice4qucs." + sim + ".cir"));
    }
    break;
  default:
    break;
  }

  if (Schematic *sch = schematicIn(w)) {
    if (sch->isDigitalCircuit()) {
      netlists.clear();
      netlists.append(QucsSettings.tempFilesDir.filePath("netlist.txt"));
    }
  }

  for (const auto &netlist : netlists) {
    editFile(netlist, /*reloadFile=*/true);
  }
}

void QucsApp::slotReloadSimulationData() {
  int diagrams = 0;
  for (QucsDoc *doc : allDocuments()) {
    auto *sch = dynamic_cast<Schematic *>(doc);
    if (sch == nullptr || sch->a_DocDiags.empty()) continue;
    sch->reloadGraphs(true);
    sch->viewport()->update();
    diagrams += int(sch->a_DocDiags.size());
  }
  statusBar()->showMessage(diagrams == 0 ? tr("No open document has a diagram.")
                                         : tr("The data of %n diagram(s) was read again.", nullptr, diagrams),
                           4000);
}

// ------------------------------------------------------------------------
// Is called to start the text editor.
void QucsApp::slotCallEditor() { editFile(QString()); }

// ------------------------------------------------------------------------
// Is called to start the filter synthesis program.
void QucsApp::slotCallFilter() {
  auto currentStyle = QApplication::style()->objectName();
  launchTool(QUCS_NAME "filter", "filter synthesis",
             (QStringList() << "-style" << currentStyle));
}

void QucsApp::slotCallActiveFilter() {
  auto currentStyle = QApplication::style()->objectName();
  launchTool(QUCS_NAME "activefilter", "active filter synthesis",
             (QStringList() << "-style" << currentStyle));
}

// ------------------------------------------------------------------------
// Is called to start the transmission line calculation program.
void QucsApp::slotCallLine() {
  auto currentStyle = QApplication::style()->objectName();
  launchTool(QUCS_NAME "trans", "line calculation",
             (QStringList() << "-style" << currentStyle));
}

// --------------------------------------------------------------
// Is called to show a dialog for creating matching circuits.
void QucsApp::slotCallMatch() {
  MatchDialog *d = new MatchDialog(this);
  d->exec();
}

// ------------------------------------------------------------------------
// Is called to start the attenuator calculation program.
void QucsApp::slotCallAtt() {
  auto currentStyle = QApplication::style()->objectName();
  launchTool(QUCS_NAME "attenuator", "attenuator calculation",
             (QStringList() << "-style" << currentStyle));
}

void QucsApp::slotCallPwrComb() {
  auto currentStyle = QApplication::style()->objectName();
  launchTool(QUCS_NAME "powercombining", "power combining calculation",
             (QStringList() << "-style" << currentStyle));
}

void QucsApp::slotCallSPAR_Viewer() {

  QStringList args; // Arguments to pass to the tool, i.e. the project folder to
                    // monitor files

  // The open project's folder, as it is named (NAME_prj or, when any
  // folder is a project, any name) and wherever it was opened from.
  if (!ProjName.isEmpty()) {
    args.append(QucsSettings.QucsWorkDir.absolutePath());
  }

  launchTool(QUCS_NAME "spar-viewer", "s-parameter viewer", args);
}

void QucsApp::slotCallRxCalc() {
  launchTool("rxcalc", "multistage receiver calculation", QStringList());
}

/*!
 * \brief launch an external application passing arguments
 *
 * \param prog  executable program name (will be transformed depending on OS)
 * \param progDesc  program description string (used for error messages)
 * \param args  arguments to pass to the executable
 */
void QucsApp::launchTool(const QString &prog, const QString &progDesc,
                         const QStringList &args, bool qucs_tool) {
  QString tooldir = qucs_tool ? QucsSettings.QucsatorDir : QucsSettings.BinDir;

  // Create command path based on the platform
  QString cmd;
#if defined(_WIN32) || defined(__MINGW32__)
  cmd = QDir(tooldir).absoluteFilePath(prog + ".exe");
#elif __APPLE__
  cmd = QDir(tooldir).absoluteFilePath(prog + ".app/Contents/MacOS/" + prog);
#else
  cmd = QDir(tooldir).absoluteFilePath(prog);
#endif

  // Validate if the file exists before attempting to execute
  if (!QFileInfo(cmd).exists()) {
    QMessageBox::critical(
        this, tr("Error"),
        tr("Executable %1 not found! \n\n(%2)").arg(progDesc, cmd));
    return;
  }

  QProcess *tool = new QProcess();

  qDebug() << "Command :" << cmd;
  tool->setWorkingDirectory(tooldir);
  tool->start(cmd, args);

  if (!tool->waitForStarted(1000)) {
    QMessageBox::critical(
        this, tr("Error"),
        tr("Cannot start %1 program! \n\n(%2)").arg(progDesc, cmd));
    delete tool;
    return;
  }

  // to kill the application first before qucs finishes exiting
  connect(this, SIGNAL(signalKillEmAll()), tool, SLOT(kill()));
}

void QucsApp::slotCallRFLayout() {
  QString input_file, netlist_file, odir;
  if (Schematic *sch = currentSchematic()) {
    if (sch->fileSuffix() == "dpl") {
      QMessageBox::critical(this, tr("Error"),
                            tr("Layouting of display pages is not supported!"));
      return;
    }
    input_file = sch->getDocName();
    QFileInfo inf(sch->getDocName());
    odir = inf.absolutePath();
    netlist_file =
        inf.absolutePath() + QDir::separator() + inf.baseName() + ".net";
    QFile f(netlist_file);
    if (!f.open(QIODevice::WriteOnly)) {
      QMessageBox::critical(this, tr("Error"), tr("Cannot write netlist!"));
      return;
    }
    QTextStream stream(&f);
    QStringList Collect;
    QPlainTextEdit *ErrText = new QPlainTextEdit(); // dummy
    int pNum = sch->prepareNetlist(stream, Collect, ErrText);
    if (!sch->getIsAnalog()) {
      QMessageBox::critical(this, tr("Error"),
                            tr("Digital schematic not supported!"));
      return;
    }
    stream << '\n';
    sch->createNetlist(stream, pNum);
    f.close();
  } else {
    QMessageBox::critical(this, tr("Error"),
                          tr("Layouting of text documents is not supported!"));
    return;
  }

  QProcess *tool = new QProcess();
  QStringList args;
  args.append("-G");
  args.append("-i");
  args.append(input_file);
  args.append("-n");
  args.append(netlist_file);
  args.append("-o");
  args.append(odir);
  tool->start(QucsSettings.RFLayoutExecutable, args);

  if (!tool->waitForStarted(1000)) {
    QMessageBox::critical(this, tr("Error"),
                          tr("Cannot start Qucs-RFLayout: \n%1")
                              .arg(QucsSettings.RFLayoutExecutable));
    delete tool;
    return;
  }
  connect(this, SIGNAL(signalKillEmAll()), tool, SLOT(kill()));
}

// --------------------------------------------------------------
void QucsApp::slotHelpIndex() {
  QDesktopServices::openUrl(QUrl("https://qucs-s-help.readthedocs.io/"));
}

void QucsApp::slotHelpQucsIndex() {
  QDesktopServices::openUrl(QUrl("https://qucs-help.readthedocs.io/"));
}

// --------------------------------------------------------------
void QucsApp::slotGettingStarted() {
  QDesktopServices::openUrl(
      QUrl("https://ra3xdh.github.io/pdf/qucs_s_tutorial.pdf"));
}

// ---------------------------------------------------------------------
// Is called when the find action is triggered.
// A text document gets the text search; a schematic the find bar under
// its pane (a component by name, a net by label, a property value).
void QucsApp::slotEditFind() {
  QWidget *Doc = DocumentTab->currentWidget();
  if (isPdfDocument(Doc) || isLayoutDocument(Doc) || isPresentationDocument(Doc) || isWordDocument(Doc)) {
    QMetaObject::invokeMethod(Doc, "showSearch");   // its own find bar (a layout's: its cells; a presentation's: its slides' text; a Word document's: its pages' text)
    return;
  }
  if (isSheetDocument(Doc) || isImageDocument(Doc) || isMultiphysicsDocument(Doc) || isRf25Document(Doc) || isMultiphysics3DDocument(Doc))
    return;   // not searched (yet); a picture has no text
  if (auto *zip = qobject_cast<ZipDoc *>(Doc)) {   // its names filtered
    zip->focusFilter();
    return;
  }
  if (isTextDocument(Doc)) {
    SearchDia->initSearch(Doc, ((TextDoc *)Doc)->textCursor().selectedText(),
                          false);
    return;
  }
  if (FindBar *bar = findBarOf(DocumentTab)) bar->open();
}

// --------------------------------------------------------------
// A text document gets the text search and replace; a schematic the find
// and replace of component property values (this schematic, the open
// ones or the project's).
void QucsApp::slotChangeProps() {
  QWidget *Doc = DocumentTab->currentWidget();
  if (isPdfDocument(Doc) || isLayoutDocument(Doc)) {
    QMetaObject::invokeMethod(Doc, "showSearch");   // nothing to replace in it
    return;
  }
  if (isSheetDocument(Doc) || isArchiveDocument(Doc) || isImageDocument(Doc) || isMultiphysicsDocument(Doc) || isRf25Document(Doc)
      || isMultiphysics3DDocument(Doc)
      || isPresentationDocument(Doc) || isWordDocument(Doc)) return;
  if (isTextDocument(Doc)) {
    ((TextDoc *)Doc)->viewport()->setFocus();

    SearchDia->initSearch(Doc, ((TextDoc *)Doc)->textCursor().selectedText(),
                          true);
    return;
  }
  if (a_findReplace == nullptr) a_findReplace = new FindReplaceDialog(this);
  a_findReplace->prepare();
  a_findReplace->show();
  a_findReplace->raise();
  a_findReplace->activateWindow();
  a_findReplace->findEdit()->setFocus();
  a_findReplace->findEdit()->selectAll();
}

// --------------------------------------------------------------
void QucsApp::slotAddToProject() {
  slotHideEdit(); // disable text edit of component property

  if (ProjName.isEmpty()) {
    QMessageBox::critical(this, tr("Error"), tr("No project open!"));
    return;
  }

  QStringList List = QFileDialog::getOpenFileNames(
      this, tr("Select files to copy"),
      lastDir.isEmpty() ? QStringLiteral(".") : lastDir, QucsFileFilter);

  if (List.isEmpty()) {
    statusBar()->showMessage(tr("No files copied."), 2000);
    return;
  }

  char *Buffer = (char *)malloc(0x10000);
  if (!Buffer)
    return; // should never happen

  QStringList FileList = List; // make a copy as recommended by Qt
  QStringList::Iterator it = FileList.begin();
  QFileInfo Info(*it);
  lastDir = Info.absolutePath(); // remember last directory

  // copy all files to project directory
  int Num;
  QFile origFile, destFile;
  while (it != FileList.end()) {
    Info.setFile(*it);
    origFile.setFileName(*it);
    destFile.setFileName(QucsSettings.QucsWorkDir.absolutePath() +
                         QDir::separator() + Info.fileName());

    if (!origFile.open(QIODevice::ReadOnly)) {
      QMessageBox::critical(this, tr("Error"),
                            tr("Cannot open \"%1\" !").arg(*it));
      it++;
      continue;
    }

    if (destFile.exists())
      if (QMessageBox::information(
              this, tr("Overwrite"),
              tr("File \"%1\" already exists.\nOverwrite ?").arg(*it),
              QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes) {
        origFile.close();
        it++;
        continue;
      }

    if (!destFile.open(QIODevice::WriteOnly)) {
      QMessageBox::critical(this, tr("Error"),
                            tr("Cannot create \"%1\" !").arg(*it));
      origFile.close();
      it++;
      continue;
    }

    // copy data
    do {
      Num = origFile.read(Buffer, 0x10000);
      if (Num < 0) {
        QMessageBox::critical(this, tr("Error"),
                              tr("Cannot read \"%1\" !").arg(*it));
        break;
      }
      Num = destFile.write(Buffer, Num);
      if (Num < 0) {
        QMessageBox::critical(this, tr("Error"),
                              tr("Cannot write \"%1\" !").arg(*it));
        break;
      }
    } while (Num == 0x10000);

    origFile.close();
    destFile.close();
    it++;
  }

  free(Buffer);
  slotUpdateTreeview();
  statusBar()->clearMessage();
}

// -----------------------------------------------------------
void QucsApp::slotCursorLeft(bool left) {
  if (!editText->isHidden())
    return; // for edit of component property ?

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  const auto selection = Doc->currentSelection();

  const auto totalCount = selection.components.size() + selection.wires.size() +
                          selection.paintings.size() +
                          selection.diagrams.size() + selection.labels.size() +
                          selection.markers.size();

  if (totalCount == selection.markers.size()) {
    Doc->markerLeftRight(left, selection.markers);
  }

  else if (totalCount == 0) {
    left ? Doc->scrollLeft(Doc->horizontalScrollBar()->singleStep())
         : Doc->scrollRight(Doc->horizontalScrollBar()->singleStep());
    Doc->viewport()->update();
    return;
  }

  // random selection. move all of them
  const auto dx = left ? -Doc->getGridX() : Doc->getGridX();
  const auto mover = [dx](Element *e) { e->moveCenter(dx, 0); };
  std::ranges::for_each(selection.paintings, mover);
  std::ranges::for_each(selection.diagrams, mover);
  std::ranges::for_each(selection.labels, mover);
  std::ranges::for_each(selection.components, mover);
  std::ranges::for_each(selection.wires, mover);
  std::ranges::for_each(selection.nodes, mover);
  Doc->healAfterKeyboardMutation();
  Doc->noteKeyboardMove();   // modified, undoable, cancellable with Escape
  Doc->viewport()->update();
}

// -----------------------------------------------------------
void QucsApp::slotCursorUp(bool up) {
  if (!editText->isHidden()) {
    // The component whose property is being edited may be gone.
    view->dropStaleElements(currentSchematic());
    if (view->focusElement == nullptr) {
      editText->setHidden(true);
      return;
    }
  }
  if (editText->isHidden()) { // for edit of component property ?
  } else if (up) {
    if (view->MAx3 == 0)
      return; // edit component namen ?
    Component *pc = (Component *)view->focusElement;
    Property *pp = pc->Props.at(view->MAx3 - 1); // current property
    int Begin = pp->Description.indexOf('[');
    if (Begin < 0)
      return; // no selection list ?
    int End = pp->Description.indexOf(editText->text(), Begin); // current
    if (End < 0)
      return; // should never happen
    End = pp->Description.lastIndexOf(',', End);
    if (End < Begin)
      return; // was first item ?
    End--;
    int Pos = pp->Description.lastIndexOf(',', End);
    if (Pos < Begin)
      Pos = Begin; // is first item ?
    Pos++;
    if (pp->Description.at(Pos) == ' ')
      Pos++; // remove leading space
    editText->setText(pp->Description.mid(Pos, End - Pos + 1));
    editText->selectAll();
    return;
  } else { // down
    if (view->MAx3 == 0)
      return; // edit component namen ?
    Component *pc = (Component *)view->focusElement;
    Property *pp = pc->Props.at(view->MAx3 - 1); // current property
    int Pos = pp->Description.indexOf('[');
    if (Pos < 0)
      return;                                             // no selection list ?
    Pos = pp->Description.indexOf(editText->text(), Pos); // current list item
    if (Pos < 0)
      return; // should never happen
    Pos = pp->Description.indexOf(',', Pos);
    if (Pos < 0)
      return; // was last item ?
    Pos++;
    if (pp->Description.at(Pos) == ' ')
      Pos++; // remove leading space
    int End = pp->Description.indexOf(',', Pos);
    if (End < 0) { // is last item ?
      End = pp->Description.indexOf(']', Pos);
      if (End < 0)
        return; // should never happen
    }
    editText->setText(pp->Description.mid(Pos, End - Pos));
    editText->selectAll();
    return;
  }

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  const auto selection = Doc->currentSelection();

  const auto totalCount = selection.components.size() + selection.wires.size() +
                          selection.paintings.size() +
                          selection.diagrams.size() + selection.labels.size() +
                          selection.markers.size();

  if (totalCount == selection.markers.size()) {
    Doc->markerUpDown(up, selection.markers);
  }

  else if (totalCount == 0) {
    up ? Doc->scrollUp(Doc->verticalScrollBar()->singleStep())
       : Doc->scrollDown(Doc->verticalScrollBar()->singleStep());
    Doc->viewport()->update();
    return;
  }

  // random selection. move all of them
  const auto dy = up ? -Doc->getGridY() : Doc->getGridY();
  const auto mover = [dy](Element *e) { e->moveCenter(0, dy); };
  std::ranges::for_each(selection.paintings, mover);
  std::ranges::for_each(selection.diagrams, mover);
  std::ranges::for_each(selection.labels, mover);
  std::ranges::for_each(selection.components, mover);
  std::ranges::for_each(selection.wires, mover);
  std::ranges::for_each(selection.nodes, mover);
  Doc->healAfterKeyboardMutation();
  Doc->noteKeyboardMove();   // modified, undoable, cancellable with Escape
  Doc->viewport()->update();
}

// -----------------------------------------------------------
// Is called if user clicked on component text of if return is
// pressed in the component text QLineEdit.
// In "view->MAx3" is the number of the current property.
void QucsApp::slotApplyCompText() {
  QFont f = QucsSettings.font;
  Schematic *Doc = currentSchematic();
  if (Doc == nullptr)
    return;
  f.setPointSizeF(Doc->getScale() * float(f.pointSize()));
  editText->setFont(f);

  view->dropStaleElements(Doc);
  Component *const component = dynamic_cast<Component *>(view->focusElement);
  if (!component)
    return; // should never happen
  view->MAx1 = component->cx + component->tx;
  view->MAy1 = component->cy + component->ty;

  // Here is a bit of *magic* and implicit coupling: the value of view->MAx3
  // comes from Component::getTextSelected, and it's equal 0 when component
  // name is clicked, N + 1 when Nth component property is clicked.
  const int component_text_index = view->MAx3;
  const bool is_name = component_text_index == 0;

  Property *const component_property =
      !is_name ? component->Props.at(component_text_index - 1) : nullptr;

  if (editText->isVisible()) { // is called the first time ?
    if (is_name) {
      const auto new_name{editText->text()};

      if (!new_name.isEmpty() && component->Name != new_name) {

        bool is_unique =
            std::none_of(Doc->a_Components->begin(), Doc->a_Components->end(),
                         [&new_name](const Component *other) {
                           return other->Name == new_name;
                         });

        if (is_unique) {
          component->Name = new_name;
          Doc->setChanged(true, true); // only one undo state
        }
      }

    } else if (component_property) { // property was applied
      if (component_property->Value != editText->text()) {
        component_property->Value = editText->text();
        Doc->recreateComponent(
            component);              // because of "Num" and schematic symbol
        Doc->setChanged(true, true); // only one undo state
      }
    }
  }

  const QString s = is_name ? component->Name : component_property->Value;

  editText->setReadOnly(false);
  QPoint editTextTopLeft;
  if (component_property) { // is it a property ?
    editTextTopLeft =
        Doc->modelToViewport(QPoint{component->cx, component->cy} +
                             component->textOrigin(component_property, Doc->viewport()));
    editTextTopLeft.rx() +=
        editText->fontMetrics()
            .boundingRect(component_property->Name + "=" + '\u0020')
            .width();

    if (component_property->Description.indexOf('[') >=
        0) // is selection list ?
      editText->setReadOnly(true);
    Expr_CompProp.setPattern("[^\"]*");
  } else { // it is the component name
    Expr_CompProp.setPattern("[\\w_]+");
    editTextTopLeft = Doc->modelToViewport(
        QPoint{component->cx + component->tx, component->cy + component->ty});
  }

  {
    auto size = editText->fontMetrics().boundingRect(s).size();
    size.rwidth() += editText->fontMetrics().averageCharWidth();
    editText->setFixedSize(size);
  }

  view->MAx2 = editTextTopLeft.x();
  view->MAy2 = editTextTopLeft.y();

  Val_CompProp.setRegularExpression(Expr_CompProp);
  editText->setValidator(&Val_CompProp);

  editText->setText(s);
  editText->setStyleSheet("color: black; background-color: " +
                          QucsSettings.BGColor.name());
  editText->setFocus();
  editText->selectAll();
  editText->setParent(Doc->viewport());
  editText->move(view->MAx2, view->MAy2);
  editText->show();
  // editText->reparent(Doc->viewport(), 0, QPoint(view->MAx2, view->MAy2),
  // true);
}

// -----------------------------------------------------------
// Is called if the text of the property edit changed, to match
// the width of the edit field.
void QucsApp::slotResizePropEdit(const QString &t) {
  editText->resize(editText->fontMetrics().boundingRect(t).width() + 4,
                   editText->fontMetrics().lineSpacing());
}

// -----------------------------------------------------------
void QucsApp::slotCreateLib() {
  slotHideEdit(); // disable text edit of component property

  if (ProjName.isEmpty()) {
    QMessageBox::critical(this, tr("Error"),
                          tr("Please open project with subcircuits!"));
    return;
  }

  // The project's subcircuits as they are now (a schematic saved since the
  // Content panel was filled is one), in a dialog of this time alone.
  Content->refresh();
  LibraryDialog d(this);
  d.fillSchematicList(Content->exportSchematic());
  d.exec();
  fillLibrariesTreeView();
}

// -----------------------------------------------------------
void QucsApp::slotImportData() {
  slotHideEdit(); // disable text edit of component property

  QString import_dir = ".";
  if (!ProjName.isEmpty()) {
    import_dir = QucsSettings.QucsWorkDir.absolutePath();
  } else {
    QString dname;
    if (isTextDocument(DocumentTab->currentWidget())) {
      TextDoc *doc = (TextDoc *)DocumentTab->currentWidget();
      dname = doc->getDocName();
    } else if (Schematic *doc = currentSchematic()) {
      dname = doc->getDocName();
    }
    QFileInfo inf(dname);
    if (inf.exists()) {
      import_dir = inf.absolutePath();
    }
  }

  ImportDialog *d = new ImportDialog(this);
  d->setImportDir(import_dir);
  if (d->exec() == QDialog::Accepted)
    slotUpdateTreeview();
}

// -----------------------------------------------------------
void QucsApp::slotExportGraphAsCsv() {
  slotHideEdit(); // disable text edit of component property
  view->dropStaleElements(currentSchematic());

  for (;;) {
    if (view->focusElement)
      if (view->focusElement->Type == isGraph)
        break;

    QMessageBox::critical(this, tr("Error"),
                          tr("Please select a diagram graph!"));
    return;
  }

  /*QString s = Q3FileDialog::getSaveFileName(
     lastDir.isEmpty() ? QStringLiteral(".") : lastDir,
     tr("CSV file")+" (*.csv);;" + tr("Any File")+" (*)",
     this, 0, tr("Enter an Output File Name"));
     */
  QString s = misc::saveFileName(
      this, tr("Enter an Output File Name"),
      lastDir.isEmpty() ? QStringLiteral(".") : lastDir,
      tr("CSV file") + " (*.csv);;" + tr("Any File") + " (*)");

  if (s.isEmpty())
    return;

  QFileInfo Info(s);
  lastDir = Info.absolutePath(); // remember last directory
  if (Info.suffix().isEmpty())
    s += ".csv";

  QFile File(s);
  if (File.exists())
    if (QMessageBox::information(
            this, tr("Info"),
            tr("Output file already exists!") + "\n" + tr("Overwrite it?"),
            QMessageBox::Yes | QMessageBox::No) == QMessageBox::No)
      return;

  if (!File.open(QIODevice::WriteOnly)) {
    QMessageBox::critical(this, QObject::tr("Error"),
                          QObject::tr("Cannot create output file!"));
    return;
  }

  QTextStream Stream(&File);

  DataX const *pD;
  Graph *g = (Graph *)view->focusElement;
  // First output the names of independent and dependent variables.
  for (unsigned ii = 0; (pD = g->axis(ii)); ++ii)
    Stream << '\"' << pD->Var << "\";";
  Stream << "\"r " << g->Var << "\";\"i " << g->Var << "\"\n";

  int n, m;
  double *py = g->cPointsY;
  int Count = g->countY * g->axis(0)->count;
  for (n = 0; n < Count; n++) {
    m = n;
    for (unsigned ii = 0; (pD = g->axis(ii)); ++ii) {
      Stream << *(pD->Points + m % pD->count) << ';';
      m /= pD->count;
    }

    Stream << *(py) << ';' << *(py + 1) << '\n';
    py += 2;
  }

  File.close();
}

void QucsApp::slotOpenRecentFile() {
  QAction *action = qobject_cast<QAction *>(sender());
  if (action) {
    gotoPage(action->data().toString());
    updateRecentFilesList(action->data().toString());
  }
}

void QucsApp::slotUpdateRecentFiles() {
  QMutableStringListIterator it(QucsSettings.RecentDocs);
  while (it.hasNext()) {
    if (!QFile::exists(it.next())) {
      it.remove();
    }
  }

  for (int i = 0; i < MaxRecentFiles; ++i) {
    if (i < QucsSettings.RecentDocs.size()) {
      fileRecentAction[i]->setText(QucsSettings.RecentDocs[i]);
      fileRecentAction[i]->setData(QucsSettings.RecentDocs[i]);
      fileRecentAction[i]->setVisible(true);
    } else {
      fileRecentAction[i]->setVisible(false);
    }
  }
  if (fileBrowser != nullptr) fileBrowser->setRecentFiles(QucsSettings.RecentDocs);
}

void QucsApp::slotClearRecentFiles() {
  QucsSettings.RecentDocs.clear();
  slotUpdateRecentFiles();
}

void QucsApp::slotOpenRecentProject() {
  QAction *recentProjAction = qobject_cast<QAction *>(sender());
  if (recentProjAction) {
    openProject(recentProjAction->data().toString());
  }
}

void QucsApp::slotUpdateRecentProjects() {
  QMutableStringListIterator it(QucsSettings.RecentProjects);
  QDir projDir;
  while (it.hasNext()) {
    // QDir::cd returns false if directory doesn't exist.
    if (!projDir.cd(it.next())) {
      it.remove();
    }
  }

  for (int i = 0; i < MaxRecentProjects; ++i) {
    if (i < QucsSettings.RecentProjects.size()) {
      projRecentActions[i]->setText(QucsSettings.RecentProjects[i]);
      projRecentActions[i]->setData(QucsSettings.RecentProjects[i]);
      projRecentActions[i]->setVisible(true);
    } else {
      projRecentActions[i]->setVisible(false);
    }
  }
}

void QucsApp::slotClearRecentProjects() {
  QucsSettings.RecentProjects.clear();
  updateRecentProjectsList();
}

/*!
 * \brief QucsApp::slotLoadModule launches the dialog to select dynamic modueles
 */
void QucsApp::slotLoadModule() {
  qDebug() << "slotLoadModule";

  LoadDialog *ld = new LoadDialog(this);
  ld->setApp(this);

  // fech list of _symbol.json
  // \todo fetch timestamp of VA, JSON, if VA newer, need to reload.

  QDir projDir = QucsSettings.QucsWorkDir.absolutePath();

  // Anywhere in the project, as Build All compiles the .va files and the
  // Content panel lists them ("sub/dir/name_symbol.json").
  const QStringList files = misc::projectFiles(projDir, {QStringLiteral("*_symbol.json")});

  // no JSON files or no a project?
  if (!files.size()) {
    QMessageBox::critical(this, tr("Error"),
                          tr("Symbol files not found in: %1\n\n"
                             "Is the project open?\n"
                             "Have you saved the Verilog-A symbols?")
                              .arg(QString(projDir.absolutePath())));
    return;
  }

  // initialize dialog

  // pass list of potential symbol files
  ld->symbolFiles << files;
  ld->projDir = projDir;
  ld->initDialog();

  // \todo check what is already loaded, offer skip, reload

  // pass stuff to ld dialog
  //  run, let user do the selections

  if (ld->exec() == QDialog::Accepted) {

    Module::vaComponents = ld->selectedComponents;

    // dialog write new bitmap into JSON
    // load, unload, reload
    // inform if symbol changed
    // populate Module::vaComponents
    // vaComponents are selected with the dialog
    // dialog should populate according to checkboxes
    // build vaComponents QMap

    // remove all previously registered modules
    QMutableHashIterator<QString, Module *> it(Module::Modules);
    while (it.hasNext()) {
      it.next();
      if (it.value()->category == QObject::tr("verilog-a user devices")) {
        it.remove();
      }
    }

    if (!Module::vaComponents.isEmpty()) {
      // Register whatever is in Module::vaComponents
      // Module::registerDynamicComponents();

      // update the combobox, set new category in view
      // pick up new category 'verilog-a user components' from
      // `Module::category`
      // set new category into view
      QucsApp::fillComboBox(true);
      CompChoose->setCurrentIndex(CompChoose->count() - 1);
      slotSetCompView(CompChoose->count() - 1);

      // icons of dynamically registered components ready to be dragged
    } else {
      // remove any previously registered icons from the listview
      int foundCat =
          CompChoose->findText(QObject::tr("verilog-a user devices"));
      if (foundCat != -1) {
        CompChoose->setCurrentIndex(foundCat);
        CompComps->clear();
      }
    }
  }

  delete ld;
}

/*!
 * \brief QucsApp::slotBuildModule runs admsXml, C++ compiler to build library
 *
 * Run the va2cpp
 * Run the cpp2lib
 *
 * TODO
 * - split into two actions, elaborate and compile?
 * - collect, parse and display output of make
 *
 */
void QucsApp::slotBuildModule() {
  qDebug() << "slotBuildModule";
  // A Verilog-A (or Verilog) source is built: not a PDF document.
  if (getDoc() == nullptr || isPdfDocument(DocumentTab->currentWidget())
      || isSheetDocument(DocumentTab->currentWidget()) || isArchiveDocument(DocumentTab->currentWidget())
      || isLayoutDocument(DocumentTab->currentWidget()) || isImageDocument(DocumentTab->currentWidget())
      || isMultiphysicsDocument(DocumentTab->currentWidget()) || isRf25Document(DocumentTab->currentWidget())
      || isMultiphysics3DDocument(DocumentTab->currentWidget())
      || isPresentationDocument(DocumentTab->currentWidget())
      || isWordDocument(DocumentTab->currentWidget())) return;

  // reset message dock on entry
  messageDock->reset();

  if (QucsSettings.DefaultSimulator == spicecompat::simNgspice) {
    buildWithOpenVAF();
    return;
  }

  messageDock->builderTabs->setTabIcon(0, QPixmap());
  messageDock->builderTabs->setTabText(0, tr("admsXml"));
  messageDock->builderTabs->setTabIcon(1, QPixmap());
  messageDock->builderTabs->setTabText(1, tr("Compiler"));
  messageDock->msgDock->setWindowTitle(tr("admsXml Dock"));

  QString make;

#if defined(_WIN32) || defined(__MINGW32__)
  make = "mingw32-make.exe"; // must be on the path!
#else
  make = "make"; // must be on the path!
#endif
  QFileInfo inf(QucsSettings.Qucsator);
  QString QucsatorPath = inf.path() + QDir::separator();

  QDir prefix = QDir(QucsatorPath + "../");

  QDir include = QDir(QucsatorPath + "../include/qucs-core");

  QString workDir = QucsSettings.QucsWorkDir.absolutePath();

  // need to cd into project to make sure output is dropped there?
  // need to cd - into previous location?
  QDir::setCurrent(workDir);

  QProcess *builder = new QProcess();
  builder->setProcessChannelMode(QProcess::MergedChannels);
  // get current va document
  QucsDoc *Doc = getDoc();
  QString vaModule = Doc->fileBase(Doc->getDocName());

  QString admsXml = misc::canonicalDir(QucsSettings.AdmsXmlBinDir);

#if defined(_WIN32) || defined(__MINGW32__)
  admsXml = QDir::toNativeSeparators(admsXml + "/" + "admsXml.exe");
#else
  admsXml = QDir::toNativeSeparators(admsXml + "/" + "admsXml");
#endif

  // admsXml emits C++
  QStringList Arguments;
  Arguments << "-f"
            << QDir::toNativeSeparators(
                   include.absoluteFilePath("va2cpp.makefile"))
            << QStringLiteral("ADMSXML=%1").arg(admsXml)
            << QStringLiteral("PREFIX=%1")
                   .arg(QDir::toNativeSeparators(prefix.absolutePath()))
            << QStringLiteral("MODEL=%1").arg(vaModule);

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert("PATH", env.value("PATH"));
  builder->setProcessEnvironment(env);

  // prepend command to log
  QString cmdString = QStringLiteral("%1 %2\n").arg(make, Arguments.join(" "));
  messageDock->admsOutput->appendPlainText(cmdString);

  qDebug() << "Command :" << make << Arguments.join(" ");
  builder->start(make, Arguments);

  // admsXml seems to communicate all via stdout, or is it because of make?
  QString vaStatus;
  if (!builder->waitForFinished()) {
    vaStatus = builder->errorString();
    qDebug() << "Make failed:" << vaStatus;
  } else {
    vaStatus = builder->readAll();
    qDebug() << "Make stdout" << vaStatus;
  }

  // build libs
  qDebug() << "\nbuild libs\n";

  Arguments.clear();

  Arguments
      << "-f"
      << QDir::toNativeSeparators(include.absoluteFilePath("cpp2lib.makefile"))
      << QStringLiteral("PREFIX=\"%1\"")
             .arg(QDir::toNativeSeparators(prefix.absolutePath()))
      << QStringLiteral("PROJDIR=\"%1\"").arg(QDir::toNativeSeparators(workDir))
      << QStringLiteral("MODEL=%1").arg(vaModule);

  // prepend command to log
  cmdString = QStringLiteral("%1 %2\n").arg(make, Arguments.join(" "));
  messageDock->cppOutput->appendPlainText(cmdString);

  builder->start(make, Arguments);

  QString cppStatus;

  if (!builder->waitForFinished()) {
    cppStatus = builder->errorString();
    qDebug() << "Make failed:" << cppStatus;
  } else {
    cppStatus = builder->readAll();
    qDebug() << "Make output:" << cppStatus;
  }
  delete builder;

  // push make output to message dock
  messageDock->admsOutput->appendPlainText(vaStatus);
  messageDock->cppOutput->appendPlainText(cppStatus);

  // the output in front
  messageDock->showBuildOutput();
}

void QucsApp::buildWithOpenVAF() {
  messageDock->builderTabs->setTabIcon(0, QPixmap());
  messageDock->builderTabs->setTabText(0, tr("OpenVAF"));
  messageDock->msgDock->setWindowTitle(tr("OpenVAF Dock"));

  QString workDir = QucsSettings.QucsWorkDir.absolutePath();
  QDir::setCurrent(workDir);

  QProcess *builder = new QProcess();
  builder->setProcessChannelMode(QProcess::MergedChannels);
  // get current va document
  QucsDoc *Doc = getDoc();
  QString vaModule = Doc->getDocName();

  QString openVAF = QucsSettings.OpenVAFExecutable;

  // (A library's source linked into the project: the file it leads to,
  // compiled beside the link.)
  const QStringList Arguments = qucs_s::osdi::compileArguments(vaModule);

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert("PATH", env.value("PATH"));
  builder->setProcessEnvironment(env);

  // prepend command to log
  QString cmdString =
      QStringLiteral("%1 %2\n").arg(openVAF, Arguments.join(" "));
  messageDock->admsOutput->appendPlainText(cmdString);

  qDebug() << "Command :" << openVAF << Arguments.join(" ");
  builder->start(openVAF, Arguments);

  // admsXml seems to communicate all via stdout, or is it because of make?
  QString vaStatus;
  if (!builder->waitForFinished()) {
    vaStatus = builder->errorString();
    qDebug() << "OpenVAF failed:" << vaStatus;
  } else {
    vaStatus = builder->readAll();
    qDebug() << "OpenVAF stdout" << vaStatus;
  }

  delete builder;

  // push make output to message dock
  messageDock->admsOutput->appendPlainText(vaStatus);

  // the output in front
  messageDock->showBuildOutput();
}

/*!
 * \brief "Build All" on the Verilog-A row of the project tree: compile
 *        every .va file of the project (in any subdirectory) with OpenVAF,
 *        one after the other, into the message dock. Needs the OpenVAF path
 *        from the application settings.
 */
void QucsApp::slotCMenuBuildAllVerilogA() {
  const QDir project(QucsSettings.QucsWorkDir.absolutePath());
  const QStringList vaFiles = misc::projectFiles(project, {"*.va"});   // relative paths
  if (vaFiles.isEmpty()) {
    QMessageBox::information(this, tr("Build All"),
                             tr("The project contains no Verilog-A (.va) files."));
    return;
  }
  QStringList files;
  for (const QString& name : vaFiles)
    files.append(project.filePath(name));
  buildVerilogA(files, tr("Build All"),
                tr("Building %n Verilog-A file(s) in %1", "", files.size()).arg(project.absolutePath()));
}

void QucsApp::slotCMenuCompileVerilogA() {
  const QStringList files = a_contentMenuVaFiles;
  if (files.isEmpty()) return;
  buildVerilogA(files, tr("Compile"),
                files.size() == 1 ? tr("Compiling %1").arg(QDir::toNativeSeparators(files.constFirst()))
                                  : tr("Compiling %n Verilog-A file(s)", "", files.size()));
}

void QucsApp::buildVerilogA(const QStringList &files, const QString &title, const QString &heading) {
  if (a_vaBuilder != nullptr) {
    QMessageBox::information(this, title, tr("A Verilog-A build is already running."));
    return;
  }

  const QString openVAF = QucsSettings.OpenVAFExecutable.trimmed();
  if (openVAF.isEmpty() || !QFileInfo(openVAF).isExecutable()) {
    QMessageBox box(QMessageBox::Warning, title,
                    openVAF.isEmpty()
                      ? tr("The OpenVAF executable is not set.")
                      : tr("The OpenVAF executable is not usable:\n%1").arg(openVAF),
                    QMessageBox::Cancel, this);
    box.setInformativeText(tr("Set \"OpenVAF Path\" under Application Settings, Locations."));
    QPushButton *settings = box.addButton(tr("Open Settings..."), QMessageBox::ActionRole);
    box.exec();
    if (box.clickedButton() == settings)
      slotApplSettings();
    return;
  }

  // Open .va documents with changes: saved first, or compiled as they are
  // on disk.
  const QDir project(QucsSettings.QucsWorkDir.absolutePath());
  QList<TextDoc *> unsaved;
  QStringList names;
  for (const QString& file : files) {
    if (TextDoc *doc = findTextDoc(file); doc != nullptr && doc->getDocChanged()) {
      unsaved.append(doc);
      names.append(QDir::toNativeSeparators(project.relativeFilePath(file)));
    }
  }
  if (!unsaved.isEmpty()) {
    QMessageBox box(QMessageBox::Question, title,
                    tr("These files have unsaved changes:\n%1").arg(names.join("\n")),
                    QMessageBox::Cancel, this);
    QPushButton *save = box.addButton(tr("Save and Compile"), QMessageBox::AcceptRole);
    QPushButton *asSaved = box.addButton(tr("Compile as Saved"), QMessageBox::ActionRole);
    box.setDefaultButton(save);
    box.exec();
    if (box.clickedButton() == save) {
      for (TextDoc *doc : std::as_const(unsaved))
        if (!saveFile(doc)) return;
    } else if (box.clickedButton() != asSaved) {
      return;
    }
  }

  messageDock->reset();
  messageDock->builderTabs->setTabText(0, tr("OpenVAF"));
  messageDock->msgDock->setWindowTitle(tr("OpenVAF Dock"));
  messageDock->admsOutput->appendPlainText(heading);
  messageDock->showBuildOutput();

  a_vaBuildQueue = files;
  a_vaBuildTotal = int(files.size());
  a_vaBuildFailed = 0;
  startNextVerilogABuild();
}

// Compiles the next queued file, or writes the summary when the queue is
// empty. The compiler runs asynchronously: its output streams into the
// dock and the GUI stays responsive (a model can take a while to compile).
void QucsApp::startNextVerilogABuild() {
  if (a_vaBuildQueue.isEmpty()) {
    const int built = a_vaBuildTotal - a_vaBuildFailed;
    messageDock->admsOutput->appendPlainText(
        a_vaBuildFailed == 0
          ? tr("\nDone: %n file(s) compiled.", "", built)
          : tr("\nDone: %1 of %2 compiled, %3 failed.").arg(built).arg(a_vaBuildTotal).arg(a_vaBuildFailed));
    messageDock->builderTabs->setTabIcon(0, QPixmap(a_vaBuildFailed != 0 ? ":/bitmaps/svg/error.svg"
                                                                         : ":/bitmaps/svg/ok_apply.svg"));
    Content->refresh();   // the .osdi files
    return;
  }

  const QString vaFile = a_vaBuildQueue.takeFirst();
  const QString openVAF = QucsSettings.OpenVAFExecutable.trimmed();
  // (A library's source linked into the project: the file it leads to,
  // compiled beside the link.)
  const QStringList arguments = qucs_s::osdi::compileArguments(vaFile);
  messageDock->admsOutput->appendPlainText(QStringLiteral("\n%1 %2").arg(openVAF, arguments.join(QLatin1Char(' '))));

  a_vaBuilder = new QProcess(this);
  a_vaBuilder->setProcessChannelMode(QProcess::MergedChannels);
  a_vaBuilder->setWorkingDirectory(QFileInfo(vaFile).absolutePath());
  connect(a_vaBuilder, &QProcess::readyRead, this, &QucsApp::slotVerilogABuildOutput);
  connect(a_vaBuilder, &QProcess::finished, this, &QucsApp::slotVerilogABuildFinished);
  connect(a_vaBuilder, &QProcess::errorOccurred, this, &QucsApp::slotVerilogABuildError);
  a_vaBuilder->start(openVAF, arguments);
}

void QucsApp::slotVerilogABuildOutput() {
  if (a_vaBuilder == nullptr) return;
  const QString out = QString::fromLocal8Bit(a_vaBuilder->readAll()).trimmed();
  if (!out.isEmpty())
    messageDock->admsOutput->appendPlainText(out);
}

void QucsApp::slotVerilogABuildFinished(int exitCode, QProcess::ExitStatus status) {
  slotVerilogABuildOutput();
  if (status != QProcess::NormalExit || exitCode != 0) {
    a_vaBuildFailed++;
    messageDock->admsOutput->appendPlainText(
        status == QProcess::NormalExit ? tr("OpenVAF exited with code %1").arg(exitCode)
                                       : tr("OpenVAF crashed"));
  }
  a_vaBuilder->deleteLater();
  a_vaBuilder = nullptr;
  startNextVerilogABuild();
}

void QucsApp::slotVerilogABuildError(QProcess::ProcessError error) {
  // finished() does not follow a start failure; account for it here.
  if (error != QProcess::FailedToStart || a_vaBuilder == nullptr) return;
  a_vaBuildFailed++;
  messageDock->admsOutput->appendPlainText(
      tr("OpenVAF could not be started: %1").arg(a_vaBuilder->errorString()));
  a_vaBuilder->deleteLater();
  a_vaBuilder = nullptr;
  startNextVerilogABuild();
}

// ----------------------------------------------------------
void QucsApp::slotHelpAbout() {
  AboutDialog *ad = new AboutDialog(this);
  ad->exec();
}

/**
 * @internal Displays the shortcut editor
 */
void QucsApp::slotShortcutDialog() {
  QucsShortcutDialog *d = new QucsShortcutDialog(this);
  d->exec();
}

////////////////////////////////////////////////////////////////
// Actions to navigate tabs
// Go to the first tab (<- left)
void QucsApp::slotFirstTab() {
  int count = DocumentTab->count();
  if (count > 0) {
    DocumentTab->setCurrentIndex(0);
  }
}

// Move to the next tab (to the right)
void QucsApp::slotNextTab() {
  int count = DocumentTab->count();
  if (count <= 1)
    return;

  int current = DocumentTab->currentIndex();
  int next = (current + 1) % count;
  DocumentTab->setCurrentIndex(next);
}

// Move to the previous tab (to the left)
void QucsApp::slotPreviousTab() {
  int count = DocumentTab->count();
  if (count <= 1)
    return;

  int current = DocumentTab->currentIndex();
  int prev = (current - 1 + count) % count;
  DocumentTab->setCurrentIndex(prev);
}

// Go to the last tab (-> right)
void QucsApp::slotLastTab() {
  int count = DocumentTab->count();
  if (count > 0) {
    DocumentTab->setCurrentIndex(count - 1);
  }
}

void QucsApp::slotSwitchToTab(int index) {
  if (index >= 0 && index < DocumentTab->count()) {
    DocumentTab->setCurrentIndex(index);
  }
}
////////////////////////////////////////////////////////////////

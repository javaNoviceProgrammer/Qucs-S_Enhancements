/*
 * printerwriter.cpp - implementation of writer to printer
 *
 * Copyright (C) 2014, Yodalee, lc85301@gmail.com
 *
 * This file is part of Qucs
 *
 * Qucs is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Qucs.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "printerwriter.h"
#include "imagedoc.h"
#include "pptx.h"
#include "pptxdoc.h"
#include "docx.h"
#include "docxdoc.h"
#include "schematic.h"
#include "textdoc.h"
#include "qucs.h"

#include <QPrinter>
#include <QPainter>
#include <QPrintDialog>

PrinterWriter::PrinterWriter()
{
  //default setting
  Printer = new QPrinter(QPrinter::HighResolution);
  /*Printer->setOptionEnabled(QPrinter::PrintSelection, true);
  Printer->setOptionEnabled(QPrinter::PrintPageRange, false);
  Printer->setOptionEnabled(QPrinter::PrintToFile, true);*/

  Printer->setPageSize(QPageSize(QPageSize::A4));
  Printer->setColorMode(QPrinter::Color);
  Printer->setFullPage(true);

  fitToPage = false;
}

PrinterWriter::~PrinterWriter()
{
  delete Printer;
}

//allow user pass parameter and print document
void
PrinterWriter::noGuiPrint(QWidget *doc, QString printFile,
    QString page, int dpi, QString color, QString orientation)
{
  //set property
  Printer->setOutputFileName(printFile);

  //page size
  if (page == "A3") {
    Printer->setPageSize(QPageSize(QPageSize::A3));
  } else if (page == "B4") {
    Printer->setPageSize(QPageSize(QPageSize::B4));
  } else if (page == "B5") {
    Printer->setPageSize(QPageSize(QPageSize::B5));
  } else {
    Printer->setPageSize(QPageSize(QPageSize::A4));
  }
  //dpi
  Printer->setResolution(dpi);
  //color
  if (color == "BW") {
    Printer->setColorMode(QPrinter::GrayScale);
  } else {
    Printer->setColorMode(QPrinter::Color);
  }
  //orientation
  if (orientation == "landscape") {
    Printer->setPageOrientation(QPageLayout::Landscape);
  } else {
    Printer->setPageOrientation(QPageLayout::Portrait);
  }
  QPainter Painter(Printer);
  if(!Painter.device()) {      // valid device available ?
    return;
  }

  // (Schematic::print() takes margins too: not QucsDoc's.)
  if (Schematic *sch = QucsApp::schematicIn(doc))
    sch->print(Printer, &Painter, Printer->printRange() == QPrinter::AllPages, fitToPage);
  else if (QucsDoc *d = QucsApp::docIn(doc))
    d->print(Printer, &Painter, Printer->printRange() == QPrinter::AllPages, fitToPage);
}

void
PrinterWriter::print(QWidget *doc)
{
  QPrintDialog *dialog = new QPrintDialog(Printer, 0);
  dialog->setWindowTitle(QObject::tr("Print Document"));
  dialog->setOption(QAbstractPrintDialog::PrintSelection);

  if (QucsApp::isTextDocument(doc))
  {
    if (dialog->exec() == QDialog::Accepted) {
       static_cast<QPlainTextEdit *>(doc)->print(Printer);
    }
  }
  else {
    // A schematic lies on its side; a PDF document's pages are upright; a
    // picture as it is shown.
    QPageLayout::Orientation orientation = QucsApp::isPdfDocument(doc) ? QPageLayout::Portrait : QPageLayout::Landscape;
    if (auto *image = qobject_cast<ImageDoc *>(doc)) {
      const QSize shown = image->view()->shownSize();
      orientation = shown.width() > shown.height() ? QPageLayout::Landscape : QPageLayout::Portrait;
    }
    // A presentation's slides as they are laid: wide ones across.
    if (auto *deck = qobject_cast<PptxDoc *>(doc); deck != nullptr && deck->presentation() != nullptr) {
      const QSizeF s = deck->presentation()->slideSize();
      orientation = s.width() >= s.height() ? QPageLayout::Landscape : QPageLayout::Portrait;
    }
    // A Word document's pages as the page in sight is laid.
    if (auto *word = qobject_cast<DocxDoc *>(doc); word != nullptr && word->document() != nullptr) {
      const QSizeF s = word->document()->pageSize(word->currentPage());
      orientation = s.width() > s.height() ? QPageLayout::Landscape : QPageLayout::Portrait;
    }
    Printer->setPageOrientation(orientation);

    if (dialog->exec() == QDialog::Accepted)
    {
      QPainter Painter(Printer);
      if(!Painter.device()) {     // valid device available ?
        delete dialog;
        return;
      }
      for (int z = Printer->copyCount(); z > 0; --z) {
        if (Printer->printerState() == QPrinter::Aborted) {
          break;
        }

        if (Schematic *sch = QucsApp::schematicIn(doc))
          sch->print(Printer, &Painter, Printer->printRange() == QPrinter::AllPages, fitToPage);
        else if (QucsDoc *d = QucsApp::docIn(doc))
          d->print(Printer, &Painter, Printer->printRange() == QPrinter::AllPages, fitToPage);
        if (z > 1 && !Printer->newPage()) {
          delete dialog;
          return;
        }
      }
    }
  }
  delete dialog;
}

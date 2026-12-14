/***************************************************************************
                              schematic_file.cpp
                             --------------------
    begin                : Sat Mar 27 2004
    copyright            : (C) 2003 by Michael Margraf
    email                : michael.margraf@alumni.tu-berlin.de
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <QtCore>
#include <QMessageBox>
#include <QDir>
#include <QStringList>
#include <QPlainTextEdit>
#include <QTextStream>
#include <QList>
#include <QProcess>
#include <QDebug>

#include "main.h"
#include "node.h"
#include "wire.h"
#include "schematic.h"

#include <algorithm>
#include <vector>
#include <cmath>
#include "diagrams/diagrams.h"
#include "paintings/paintings.h"
#include "components/spicefile.h"
#include "components/vhdlfile.h"
#include "components/verilogfile.h"
#include "components/libcomp.h"
#include "components/sparamfile.h"
#include "module.h"
#include "misc.h"
#include "conductor_index.h"
#include "extsimkernels/abstractspicekernel.h"
#include "extsimkernels/s2spice.h"
#include "vamodule.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>

#include <optional>
#include "spicecomponents/sp_libraryexport.h"


// Here the subcircuits, SPICE components etc are collected. It must be
// global to also work within the subcircuits.
SubMap FileList;

namespace {

// A schematic's Document Settings > Library as the first line of an undo
// step carries them: "<Library>" for the defaults, or with their values.
QString libraryUndoText(const LibrarySettings& s)
{
  if (s.isDefault()) return QStringLiteral("<Library>");
  const QJsonObject o{{QStringLiteral("osdi"), s.alwaysLoadOSDI},
                      {QStringLiteral("cards"), s.modelCards},
                      {QStringLiteral("always"), s.alwaysModelCards},
                      {QStringLiteral("gnd"), int(s.groundPin)}};
  return QStringLiteral("<Library ") + QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)) + QLatin1Char('>');
}

// Read back: none from a text without them (one made to replace the
// elements alone, replaceContent()), which leaves them as they are.
std::optional<LibrarySettings> libraryFromUndoText(const QString& text)
{
  if (text == QLatin1String("<Library>")) return LibrarySettings{};
  if (!text.startsWith(QLatin1String("<Library ")) || !text.endsWith(QLatin1Char('>'))) return std::nullopt;
  const QJsonObject o = QJsonDocument::fromJson(text.mid(9, text.size() - 10).toUtf8()).object();
  LibrarySettings s;
  s.alwaysLoadOSDI = o.value(QLatin1String("osdi")).toBool();
  s.modelCards = o.value(QLatin1String("cards")).toString();
  s.alwaysModelCards = o.value(QLatin1String("always")).toBool();
  const int pin = o.value(QLatin1String("gnd")).toInt(-1);
  s.groundPin = pin == 1 ? LibrarySettings::With : pin == 0 ? LibrarySettings::Without : LibrarySettings::Default;
  return s;
}

} // namespace


// -------------------------------------------------------------
// Creates a Qucs file format (without document properties) in the returning
// string. This is used to copy the selected elements into the clipboard.
QString Schematic::createClipboardFile()
{
  int z=0;  // counts selected elements

  QString s("<Qucs Schematic " PACKAGE_VERSION ">\n");

  // Build element document.
  s += "<Components>\n";
  for(Component* pc : *a_Components)
    if(pc->isSelected) {
      s += pc->save()+"\n";  z++; }
  s += "</Components>\n";

  s += "<Wires>\n";
  for(Wire* pw : *a_Wires)
    if(pw->isSelected) {
      z++;
      if(pw->hasLabel()) if(!pw->label()->isSelected) {
        s += pw->save().section('"', 0, 0)+"\"\" 0 0 0>\n";
        continue;
      }
      s += pw->save()+"\n";
    }
  for(Node *pn : *a_Nodes)
    if(pn->hasLabel()) if(pn->label()->isSelected) {
      s += pn->label()->save()+"\n";  z++; }
  s += "</Wires>\n";

  s += "<Diagrams>\n";
  for(Diagram* pd : *a_Diagrams)
    if(pd->isSelected) {
      s += pd->save()+"\n";  z++; }
  s += "</Diagrams>\n";

  s += "<Paintings>\n";
  for(Painting* pp : *a_Paintings)
    if(pp->isSelected)
      if ((a_isSymbolOnly && pp->Name.startsWith(".PortSym")) || pp->Name.at(0) != '.') {  // subcircuit specific -> do not copy
        s += "<"+pp->save()+">\n";  z++; }
  s += "</Paintings>\n";

  if(z == 0) return "";   // return empty if no selection

  return s;
}

// -------------------------------------------------------------
// Only read fields without loading them.
bool Schematic::loadIntoNothing(QTextStream *stream)
{
  QString Line, cstr;
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if(Line.startsWith("</")) return true;
  }

  misc::reportError(QObject::tr("Format Error:\n'Painting' field is not closed!"));
  return false;
}

// -------------------------------------------------------------
// Paste from clipboard.
bool Schematic::pasteFromClipboard(QTextStream *stream, std::list<Element*> *pe)
{
  // First, check if clipboard contains image data or file path
  QClipboard* clipboard = QApplication::clipboard();
  // Null when the platform has no clipboard (offscreen, some Wayland
  // compositors) or nothing was ever copied.
  const QMimeData* mimeData = clipboard->mimeData();

  // Check for image data first
  if (mimeData && mimeData->hasImage()) {
    QImage clipboardImage = clipboard->image();
    if (!clipboardImage.isNull()) {
      // Create an ImagePainting with the clipboard image
      ImagePainting* imagePainting = new ImagePainting();

      // Convert QImage to QPixmap and set it
      QPixmap pixmap = QPixmap::fromImage(clipboardImage);

      // Set the image data directly in the ImagePainting
      imagePainting->setImageFromPixmap(pixmap);
      imagePainting->setPlacement(0, 0, clipboardImage.width(), clipboardImage.height());

      // Add to the elements list
      pe->push_back(imagePainting);

      return true;
    }
  }

  // Check for text that might be a file path to an image
  if (mimeData && mimeData->hasText()) {
    QString clipboardText = clipboard->text().trimmed();

    // Check if the text looks like a file path and if it's an image file
    if (!clipboardText.isEmpty() && isImageFilePath(clipboardText)) {
      ImagePainting* imagePainting = new ImagePainting();
      imagePainting->setImageFromPath(clipboardText);

      if (!imagePainting->embeddedImage().isNull()) {
        imagePainting->setPlacement(0, 0, imagePainting->getImageWidth(),
                                    imagePainting->getImageHeight());
        pe->push_back(imagePainting);
        return true;
      }
      delete imagePainting;
    }
  }

  // Check for file URLs (drag and drop from file manager)
  if (mimeData && mimeData->hasUrls()) {
    QList<QUrl> urls = mimeData->urls();
    for (const QUrl& url : urls) {
      if (url.isLocalFile()) {
        QString filePath = url.toLocalFile();
        if (isImageFilePath(filePath)) {
          ImagePainting* imagePainting = new ImagePainting();
          imagePainting->setImageFromPath(filePath);

          if (imagePainting->embeddedImage().isNull()) {
            delete imagePainting;
            continue;
          }

          // Set position (offset multiple images if there are several)
          const int defaultX = 100 + (pe->size() * 20); // Offset each image
          const int defaultY = 100 + (pe->size() * 20);
          imagePainting->setPlacement(defaultX, defaultY,
                                      defaultX + imagePainting->getImageWidth(),
                                      defaultY + imagePainting->getImageHeight());

          // Add to the elements list
          pe->push_back(imagePainting);
        }
      }
    }

    // If we processed any image files, return true
    if (!pe->empty()) {
      return true;
    }
  }

  // If no image in clipboard, proceed with normal text-based clipboard processing
  return pasteText(stream, pe);
}

// -------------------------------------------------------------
// The elements of a schematic's text as copied (<Qucs Schematic VERSION>,
// then its fields): what a paste puts down, the system clipboard aside.
bool Schematic::pasteText(QTextStream *stream, std::list<Element*> *pe)
{
  QString Line;
  Line = stream->readLine();
  if(Line.left(16) != "<Qucs Schematic ")   // wrong file type ?
    return false;
  QString s = PACKAGE_VERSION;
  Line = Line.mid(16, Line.length()-17);
  if(Line != s) {  // wrong version number ?
    misc::reportError(QObject::tr("Wrong document version: ")+Line);
    return false;
  }
  // read content in symbol edit mode *************************
  if(a_symbolMode) {
    while(!stream->atEnd()) {
      Line = stream->readLine();
      if(Line == "<Components>") {
        if(!loadIntoNothing(stream)) return false; }
      else
      if(Line == "<Wires>") {
        if(!loadIntoNothing(stream)) return false; }
      else
      if(Line == "<Diagrams>") {
        if(!loadIntoNothing(stream)) return false; }
      else
      if(Line == "<Paintings>") {
        if(!loadPaintings(stream, (std::list<Painting*>*)pe)) return false; }
      else {
        misc::reportError(QObject::tr("Clipboard Format Error:\nUnknown field!"));
        return false;
      }
    }
    return true;
  }
  // read content in schematic edit mode *************************
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if(Line == "<Components>") {
      if(!loadComponents(stream, (std::list<Component*>*)pe)) return false; }
    else
    if(Line == "<Wires>") {
      if(!loadWires(stream, pe)) return false; }
    else
    if(Line == "<Diagrams>") {
      if(!loadDiagrams(stream, (std::list<Diagram*>*)pe)) return false; }
    else
    if(Line == "<Paintings>") {
      if(!loadPaintings(stream, (std::list<Painting*>*)pe)) return false; }
    else {
      misc::reportError(QObject::tr("Clipboard Format Error:\nUnknown field!"));
      return false;
    }
  }
  return true;
}

bool Schematic::isImageFilePath(const QString& path) {
  return qucs_s::EmbeddedImage::isSupportedFile(path);
}


// -------------------------------------------------------------
// Writes this schematic's symbol into a file of its own - the same shape
// a ".sym" document is saved in - so that another schematic can take it.
bool Schematic::saveSymbolToFile(const QString& path)
{
  QFile file(path);
  if(!file.open(QIODevice::WriteOnly)) return false;

  QTextStream stream(&file);
  stream << "<Qucs Schematic " << PACKAGE_VERSION << ">\n";
  stream << "<Symbol>\n";
  for(auto* pp : a_SymbolPaints)
    stream << "  <" << pp->save() << ">\n";
  stream << "</Symbol>\n";
  stream.flush();

  const bool ok = file.error() == QFile::NoError;
  file.close();
  return ok;
}

// -------------------------------------------------------------
// Replaces the drawing of this schematic's symbol with the one in
// another file (a ".sym", or the symbol of a schematic). The ports stay
// as this schematic has them - their numbers belong to it - but each
// moves to where the file puts the port of the same number. Returns
// what went wrong, or an empty string.
QString Schematic::loadSymbolFromFile(const QString& path)
{
  QFile file(path);
  if(!misc::isPlainFile(path) || !file.open(QIODevice::ReadOnly))
    return QObject::tr("Cannot read \"%1\".").arg(path);

  QString text = QString::fromUtf8(file.readAll());
  file.close();

  QTextStream stream(&text, QIODevice::ReadOnly);
  QString line = stream.readLine().trimmed();
  if(!line.startsWith("<Qucs Schematic "))
    return QObject::tr("\"%1\" is not a Qucs-S document.").arg(path);

  while(!stream.atEnd()) {
    line = stream.readLine().trimmed();
    if(line == "<Symbol>") break;
  }
  if(line != "<Symbol>")
    return QObject::tr("\"%1\" holds no symbol.").arg(path);

  std::list<Painting*> loaded;
  if(!loadPaintings(&stream, &loaded)) {
    for(auto* pp : loaded) delete pp;
    return QObject::tr("The symbol in \"%1\" could not be read.").arg(path);
  }
  if(loaded.empty()) {
    return QObject::tr("The symbol in \"%1\" is empty.").arg(path);
  }

  // Out with the old drawing, the ports excepted.
  for(auto pp = a_SymbolPaints.begin(); pp != a_SymbolPaints.end();) {
    if((*pp)->Name == ".PortSym ") { ++pp; continue; }
    delete *pp;
    pp = a_SymbolPaints.erase(pp);
  }

  for(Painting* pp : loaded) {
    if(pp->Name != ".PortSym ") {
      a_SymbolPaints.push_back(pp);
      continue;
    }
    // A port of the incoming symbol places ours of the same number; one
    // this schematic does not have is dropped, and one it has that the
    // file does not place simply stays where it was.
    const PortSymbol* incoming = static_cast<PortSymbol*>(pp);
    for(auto* mine : a_SymbolPaints)
      if(mine->Name == ".PortSym "
         && static_cast<PortSymbol*>(mine)->numberStr == incoming->numberStr) {
        static_cast<PortSymbol*>(mine)->placeLike(*incoming);
        break;
      }
    delete pp;
  }

  adjustPortNumbers();   // the names and directions are this schematic's
  return QString();
}

// -------------------------------------------------------------
int Schematic::saveSymbolCpp (void)
{
  QFileInfo info (a_DocName);
  QString cppfile = info.absolutePath () + QDir::separator() + a_DataSet;
  QFile file (cppfile);

  if (!file.open (QIODevice::WriteOnly)) {
    misc::reportError(QObject::tr("Cannot save C++ file \"%1\"!").arg(cppfile));
    return -1;
  }

  QTextStream stream (&file);

  // automatically compute boundings of drawing
  int xmin = INT_MAX;
  int ymin = INT_MAX;
  int xmax = INT_MIN;
  int ymax = INT_MIN;
  int x1, y1;
  int maxNum = 0;

  stream << "  // symbol drawing code\n";
  for (auto* pp : a_SymbolPaints) {
    if (pp->Name == ".ID ") continue;
    if (pp->Name == ".PortSym ") {
      if (((PortSymbol*)pp)->numberStr.toInt() > maxNum)
        maxNum = ((PortSymbol*)pp)->numberStr.toInt();
      x1 = ((PortSymbol*)pp)->cx;
      y1 = ((PortSymbol*)pp)->cy;
      if (x1 < xmin) xmin = x1;
      if (x1 > xmax) xmax = x1;
      if (y1 < ymin) ymin = y1;
      if (y1 > ymax) ymax = y1;
      continue;
    }
    auto br = pp->boundingRect();
    xmin = std::min(xmin, br.left());
    xmax = std::max(xmax, br.left() + br.width());
    ymin = std::min(ymin, br.top());
    ymax = std::max(ymax, br.top() + br.height());

    stream << "  " << pp->saveCpp () << "\n";
  }

  stream << "\n  // terminal definitions\n";
  for (int i = 1; i <= maxNum; i++) {
    for (auto* pp : a_SymbolPaints) {
      if (pp->Name == ".PortSym ") {
        if (((PortSymbol*)pp)->numberStr.toInt() == i) {
          stream << "  " << pp->saveCpp () << "\n";
        }
      }
    }
  }

  stream << "\n  // symbol boundings\n"
    << "  x1 = " << xmin << "; " << "  y1 = " << ymin << ";\n"
    << "  x2 = " << xmax << "; " << "  y2 = " << ymax << ";\n";

  stream << "\n  // property text position\n";
  for (auto* pp : a_SymbolPaints)
    if (pp->Name == ".ID ")
      stream << "  " << pp->saveCpp () << "\n";

  file.close ();
  return 0;
}

int Schematic::savePropsJSON()
{
  QFileInfo info (a_DocName);
  const QString base = info.absolutePath() + QDir::separator() + info.baseName();
  const QString vafilename = base + ".va";
  const QString osdifile = base + ".osdi";
  const QString jsonfile = base + "_props.json";

  QFile vafile(vafilename);
  if (!vafile.open (QIODevice::ReadOnly)) {
    misc::reportError(QObject::tr("Cannot open Verilog-A file \"%1\"!").arg(vafilename));
    return -1;
  }
  const QString source = QString::fromUtf8(vafile.readAll());
  vafile.close();

  // The library OpenVAF built knows the parameters best (their units, the
  // instance ones) - if it was built from this source; the source itself
  // otherwise, and before there is a library.
  qucs_s::vamodule::VerilogModule module;
  const QFileInfo osdi(osdifile);
  QString why;
  const bool fromLibrary = osdi.exists() && osdi.lastModified() >= QFileInfo(vafilename).lastModified()
                           && qucs_s::vamodule::readOsdi(osdifile, info.baseName(), &module, &why);
  if (!why.isEmpty())
    qWarning().noquote() << why << "- the parameters are read from" << vafilename;
  if (!fromLibrary)
    module = qucs_s::vamodule::readSource(source, info.baseName());
  if (module.name.isEmpty()) {
    misc::reportError(QObject::tr("There is no module in the Verilog-A file \"%1\"!").arg(vafilename));
    return -1;
  }

  QFile file (jsonfile);
  if (!file.open (QIODevice::WriteOnly)) {
    misc::reportError(QObject::tr("Cannot save JSON props file \"%1\"!").arg(jsonfile));
    return -1;
  }
  file.write(QJsonDocument(qucs_s::vamodule::propsObject(module)).toJson(QJsonDocument::Indented));
  return 0;
}

// save symbol paintings in JSON format
int Schematic::saveSymbolJSON()
{
  QFileInfo info (a_DocName);
  QString jsonfile = info.absolutePath () + QDir::separator()
                   + info.baseName() + "_sym.json";

  qDebug() << "saveSymbolJson for " << jsonfile;

  QFile file (jsonfile);

  if (!file.open (QIODevice::WriteOnly)) {
    misc::reportError(QObject::tr("Cannot save JSON symbol file \"%1\"!").arg(jsonfile));
    return -1;
  }

  QTextStream stream (&file);

  // automatically compute boundings of drawing
  int xmin = INT_MAX;
  int ymin = INT_MAX;
  int xmax = INT_MIN;
  int ymax = INT_MIN;
  int x1, y1;
  int maxNum = 0;

  stream << "{\n";

  stream << "\"paintings\" : [\n";

  // symbol drawing code"
  for (auto* pp : a_SymbolPaints) {
    if (pp->Name == ".ID ") continue;
    if (pp->Name == ".PortSym ") {
      if (((PortSymbol*)pp)->numberStr.toInt() > maxNum)
        maxNum = ((PortSymbol*)pp)->numberStr.toInt();
      x1 = ((PortSymbol*)pp)->cx;
      y1 = ((PortSymbol*)pp)->cy;
      if (x1 < xmin) xmin = x1;
      if (x1 > xmax) xmax = x1;
      if (y1 < ymin) ymin = y1;
      if (y1 > ymax) ymax = y1;
      continue;
    }
    auto br = pp->boundingRect();
    xmin = std::min(xmin, br.left());
    xmax = std::max(xmax, br.left() + br.width());
    ymin = std::min(ymin, br.top());
    ymax = std::max(ymax, br.top() + br.height());
    stream << "  " << pp->saveJSON() << "\n";
  }

  // terminal definitions
  //stream << "terminal \n";
  for (int i = 1; i <= maxNum; i++) {
    for (auto* pp : a_SymbolPaints) {
      if (pp->Name == ".PortSym ") {
        if (((PortSymbol*)pp)->numberStr.toInt() == i) {
          stream << "  " << pp->saveJSON () << "\n";
        }
      }
    }
  }

  stream << "],\n"; //end of paintings JSON array

  // symbol boundings
  stream
    << "  \"x1\" : " << xmin << ",\n" << "  \"y1\" : " << ymin << ",\n"
    << "  \"x2\" : " << xmax << ",\n" << "  \"y2\" : " << ymax << ",\n";

  // property text position
  for (auto* pp : a_SymbolPaints)
    if (pp->Name == ".ID ")
      stream << "  " << pp->saveJSON () << "\n";

  stream << "}\n";

  file.close ();
  return 0;


}

// -------------------------------------------------------------
// Returns the number of subcircuit ports.
bool Schematic::writeTo(const QString& path)
{
  return writeDocument(path);
}

// Serialises the document (or, for a .sym document, only its symbol) into
// the given file. Everything that saveDocument() does beyond that - the
// Verilog-A symbol exports - is not part of writing the document itself.
bool Schematic::writeDocument(const QString& path)
{
  QFile file(path);
  if(!file.open(QIODevice::WriteOnly))
    return false;

  QTextStream stream(&file);
  writeDocumentTo(stream);
  stream.flush();
  file.close();
  return true;
}

QString Schematic::documentText()
{
  QString text;
  QTextStream stream(&text);
  writeDocumentTo(stream);
  stream.flush();
  return text;
}

bool Schematic::replaceContent(const QString& text, QString* error, QStringList* notes)
{
  const auto fail = [error](const QString& why) {
    if (error != nullptr) *error = why;
    return false;
  };
  if (a_symbolMode)
    return fail(QObject::tr("The document shows its symbol: switch to the schematic first."));

  // The sections as they are now, from the undo record: components, wires
  // (and labels), diagrams, paintings, each ended by "</>".
  const QString before = createUndoString('*');
  QStringList parts = before.section(QLatin1Char('\n'), 1).split(QStringLiteral("</>\n"));
  while (parts.size() < 4) parts << QString();

  // Those the text gives, in their place.
  const char* const names[] = {"Components", "Wires", "Diagrams", "Paintings"};
  bool any = false;
  for (int i = 0; i < 4; ++i) {
    const QString open = QStringLiteral("<%1>").arg(QLatin1String(names[i]));
    const QString close = QStringLiteral("</%1>").arg(QLatin1String(names[i]));
    const qsizetype from = text.indexOf(open);
    if (from < 0) continue;
    const qsizetype to = text.indexOf(close, from);
    if (to < 0) return fail(QObject::tr("The <%1> section is not closed.").arg(QLatin1String(names[i])));
    QString body = text.mid(from + open.size(), to - from - open.size()).trimmed();
    if (!body.isEmpty()) body += QLatin1Char('\n');
    parts[i] = body;
    any = true;
  }
  if (!any)
    return fail(QObject::tr("There is no <Components>, <Wires>, <Diagrams> or <Paintings> section in it."));

  QString next = QStringLiteral("*\n");
  for (int i = 0; i < 4; ++i) {
    // One element to a line, as the loaders read them.
    QStringList lines;
    for (const QString& line : parts[i].split(QLatin1Char('\n')))
      if (!line.trimmed().isEmpty()) lines << QStringLiteral("  ") + line.trimmed();
    next += lines.join(QLatin1Char('\n')) + (lines.isEmpty() ? QString() : QStringLiteral("\n")) + QStringLiteral("</>\n");
  }

  misc::ErrorCapture capture;
  a_loadNotes.clear();
  a_loadShortNotes.clear();
  if (!rebuild(&next)) {
    QString back = before;
    rebuild(&back);
    updateAllBoundingRect();
    viewport()->update();
    const QStringList why = capture.errors();
    return fail(why.isEmpty() ? QObject::tr("It does not read as a schematic.") : why.join(QLatin1Char('\n')));
  }
  // A component line with a value too many: refused, as its values are
  // likely shifted - the text is the caller's, and can be put right.
  if (const QStringList notes = takeLoadNotes(); !notes.isEmpty()) {
    QString back = before;
    rebuild(&back);
    updateAllBoundingRect();
    viewport()->update();
    return fail(QObject::tr("%1. Each component line has its type's properties in order, each a value in quotes and 1 or 0 "
                            "(shown); describe_component_type lists them. (A file of an older Qucs may carry values its "
                            "type has since dropped: open it with open_document.)").arg(notes.join(QStringLiteral("; "))));
  }
  if (notes != nullptr) *notes = std::exchange(a_loadShortNotes, {});
  a_loadShortNotes.clear();
  // A Library Export the text brings: it holds the library settings.
  if (const QString settled = settleLibrarySettings(); !settled.isEmpty() && notes != nullptr) *notes << settled;
  // The diagrams are new: their traces read the dataset (undo does so too).
  reloadGraphs();
  setChanged(true, true);
  updateAllBoundingRect();
  viewport()->update();
  return true;
}

QString Schematic::snapshot()
{
  return createUndoString('*');
}

QStringList Schematic::undoStates() const
{
  QStringList states;
  for (const UndoState* s : a_undoAction) states << (s != nullptr ? s->text() : QString());
  return states;
}

QString Schematic::undoState(int index) const
{
  return index >= 0 && index < a_undoAction.size() && a_undoAction.at(index) != nullptr ? a_undoAction.at(index)->text() : QString();
}

UndoState::UndoState(const QString& text)
    : m_op(text.size() > 0 ? text.at(0) : QChar(' ')), m_mark(text.size() > 1 ? text.at(1) : QChar(' ')),
      m_packed(qCompress(QStringView(text).mid(std::min<qsizetype>(2, text.size())).toUtf8(), 1))
{
}

QString UndoState::text() const
{
  return QString(m_op) + m_mark + QString::fromUtf8(qUncompress(m_packed));
}

void Schematic::restore(const QString& state)
{
  QString s = state;
  rebuild(&s);
  reloadGraphs();
  updateAllBoundingRect();
  viewport()->update();
}

QPair<QString, QString> Schematic::snapshotAll()
{
  return {createUndoString('*'), createSymbolUndoString('*')};
}

Schematic::UndoStacks Schematic::undoStacks() const
{
  UndoStacks stacks;
  for (const UndoState* s : a_undoAction) stacks.action << *s;   // (packed, shared)
  for (const QString* s : a_undoSymbol) stacks.symbol << *s;
  stacks.actionIdx = a_undoActionIdx;
  stacks.symbolIdx = a_undoSymbolIdx;
  return stacks;
}

void Schematic::setUndoStacks(const UndoStacks& stacks)
{
  // Whole, as they were: the steps made since forgotten, as if never made
  // (a preview's) - and the redo steps its first step cut off, and the
  // oldest ones a full stack dropped, back. (Cut back to where they stood,
  // the redo steps were lost.)
  qDeleteAll(a_undoAction);
  a_undoAction.clear();
  for (const UndoState& s : stacks.action) a_undoAction.append(new UndoState(s));
  qDeleteAll(a_undoSymbol);
  a_undoSymbol.clear();
  for (const QString& s : stacks.symbol) a_undoSymbol.append(new QString(s));
  a_undoActionIdx = std::min<int>(stacks.actionIdx, int(a_undoAction.size()) - 1);
  a_undoSymbolIdx = std::min<int>(stacks.symbolIdx, int(a_undoSymbol.size()) - 1);
  a_keyboardMoveOpen = false;
  const bool symbol = a_symbolMode;
  const int idx = symbol ? a_undoSymbolIdx : a_undoActionIdx;
  const qsizetype count = symbol ? a_undoSymbol.size() : a_undoAction.size();
  emit signalUndoState(idx > 0);
  emit signalRedoState(idx < count - 1);
}

bool Schematic::restoreAll(const QPair<QString, QString>& state)
{
  return restoreAll(state, true);
}

bool Schematic::restoreAll(const QPair<QString, QString>& state, bool record)
{
  // (The first character of an undo string says what made it.)
  const bool schematicChanged = createUndoString('*').mid(1) != state.first.mid(1);
  const bool symbolChanged = createSymbolUndoString('*').mid(1) != state.second.mid(1);
  if (schematicChanged) {
    QString s = state.first;
    rebuild(&s);
    reloadGraphs();
  }
  if (symbolChanged) {
    QString s = state.second;
    rebuildSymbol(&s);
  }
  // One step to undo in each stack whose part changed: setChanged()
  // records in the one of the mode it is in.
  const bool mode = a_symbolMode;
  if (!record) {
    updateAllBoundingRect();
    viewport()->update();
    return schematicChanged || symbolChanged;
  }
  if (schematicChanged) {
    a_symbolMode = false;
    setChanged(true, true);
  }
  if (symbolChanged) {
    a_symbolMode = true;
    setChanged(true, true);
  }
  a_symbolMode = mode;
  updateAllBoundingRect();
  viewport()->update();
  return schematicChanged || symbolChanged;
}

void Schematic::writeDocumentTo(QTextStream& stream)
{
  stream << "<Qucs Schematic " << PACKAGE_VERSION << ">\n";

  // Special case of saving a file when we want to save *only*
  // the symbol defintion (i.e. to create a "symbol file")
  if (a_DocName.endsWith(".sym")) {
      stream << "<Symbol>\n";
      for(auto* pp : a_SymbolPaints) {
          stream << "  <" << pp->save() << ">\n";
      }
      stream << "</Symbol>\n";
      return;
  }

  stream << "<Properties>\n";
  // The view - the scroll and zoom - as the file had it: a schematic opens
  // fitted to the window (showAll()), so what it held of the view was not
  // used, and it changed with every save - a diff's noise, a merge's
  // conflict. One with none yet: the view now, kept from then on.
  if (a_fileView.isEmpty()) {
    QString view;
    QTextStream line(&view);
    if(a_symbolMode) {
      line << "<View=" << a_tmpViewX1<<","<<a_tmpViewY1<<","
        << a_tmpViewX2<<","<<a_tmpViewY2<< ",";
      line <<a_tmpScale<<","<<a_tmpPosX<<","<<a_tmpPosY << ">";
    }
    else {
      line << "<View=" << a_ViewX1<<","<<a_ViewY1<<","
        << a_ViewX2<<","<<a_ViewY2<< ",";
      line << a_Scale <<","<<contentsX()<<","<<contentsY() << ">";
    }
    line.flush();
    a_fileView = view;
  }
  stream << "  " << a_fileView << "\n";
  stream << "  <Grid=" << a_GridX<<","<<a_GridY<<","
    << a_GridOn << ">\n";
  stream << "  <DataSet=" << a_DataSet << ">\n";
  stream << "  <DataDisplay=" << a_DataDisplay << ">\n";
  stream << "  <OpenDisplay=" << a_SimOpenDpl << ">\n";
  stream << "  <Script=" << a_Script << ">\n";
  stream << "  <RunScript=" << a_SimRunScript << ">\n";
  stream << "  <showFrame=" << static_cast<int>(a_showFrame) << ">\n";
  // (Only when set: a Qucs-S that does not know it refuses the file. While
  // a Library Export is placed they are its, and these are cleared:
  // settleLibrarySettings().)
  if (a_library.alwaysLoadOSDI) stream << "  <AlwaysLoadOSDI=1>\n";
  if (a_library.alwaysModelCards) stream << "  <AlwaysModelCards=1>\n";
  if (a_library.groundPin != LibrarySettings::Default)
    stream << "  <LibraryGroundPin=" << (a_library.groundPin == LibrarySettings::With ? 1 : 0) << ">\n";
  if (!a_probeSaves.isEmpty()) stream << "  <ProbeSaves=" << a_probeSaves.join(QLatin1Char(' ')) << ">\n";
  // Values at the Marker shown: kept, with the marker they follow by its
  // number among all the diagrams' markers (0: the selected or first) -
  // they were gone after a save and reopening.
  if (a_cursorValues) {
    int number = 0, k = 0;
    for (const Diagram *d : a_DocDiags)
      for (const Marker *m : d->markers()) {
        ++k;
        if (m == a_cursorMarker) number = k;
      }
    stream << "  <ValuesAtMarker=" << number << ">\n";
  }
  if (!a_library.modelCards.trimmed().isEmpty()) {   // (lines and \ escaped, as a frame's text is)
    QString cards = a_library.modelCards.trimmed();
    misc::convert2ASCII(cards);
    stream << "  <ModelCards=" << cards << ">\n";
  }

  QString t;
  misc::convert2ASCII(t = a_Frame_Text0);
  stream << "  <FrameText0=" << t << ">\n";
  misc::convert2ASCII(t = a_Frame_Text1);
  stream << "  <FrameText1=" << t << ">\n";
  misc::convert2ASCII(t = a_Frame_Text2);
  stream << "  <FrameText2=" << t << ">\n";
  misc::convert2ASCII(t = a_Frame_Text3);
  stream << "  <FrameText3=" << t << ">\n";
  stream << "</Properties>\n";

  stream << "<Symbol>\n";     // save all paintings for symbol
  for(auto* pp : a_SymbolPaints)
    stream << "  <" << pp->save() << ">\n";
  stream << "</Symbol>\n";

  stream << "<Components>\n";    // save all components
  for(Component *pc : a_DocComps)
    stream << "  " << pc->save() << "\n";
  stream << "</Components>\n";

  stream << "<Wires>\n";    // save all wires
  for(Wire *pw : a_DocWires)
    stream << "  " << pw->save() << "\n";

  // save all labeled nodes as wires
  for(Node *pn : a_DocNodes)
    if(pn->hasLabel()) stream << "  " << pn->label()->save() << "\n";
  stream << "</Wires>\n";

  stream << "<Diagrams>\n";    // save all diagrams
  for(Diagram *pd : a_DocDiags)
    stream << "  " << pd->save() << "\n";
  stream << "</Diagrams>\n";

  stream << "<Paintings>\n";     // save all paintings
  for(auto* pp : a_DocPaints)
    stream << "  <" << pp->save() << ">\n";
  stream << "</Paintings>\n";
}

int Schematic::saveDocument()
{
  if(!writeDocument(a_DocName)) {
    misc::reportError(QObject::tr("Cannot save document!"));
    return -1;
  }

  // additionally save symbol C++ code if in a symbol drawing and the
  // associated file is a Verilog-A file
  if (fileSuffix () == "sym") {
    if (fileSuffix (a_DataDisplay) == "va") {
      saveSymbolCpp ();
      saveSymbolJSON ();
      if (QucsSettings.DefaultSimulator == spicecompat::simNgspice) {
          savePropsJSON();
      } else if (QucsSettings.DefaultSimulator == spicecompat::simQucsator) {
          // TODO slit this into another method, or merge into saveSymbolJSON
          // handle errors in separate
          qDebug() << "  -> Run adms for symbol";

          QString vaFile;

    //      QDir prefix = QDir(QucsSettings.BinDir);

          QFileInfo inf(QucsSettings.Qucsator);
          QString QucsatorPath = inf.path()+QDir::separator();
          QDir include = QDir(QucsatorPath+"../include/qucs-core");

          //pick admsXml from settings
          QString admsXml = misc::canonicalDir(QucsSettings.AdmsXmlBinDir);

#if defined(_WIN32) || defined(__MINGW32__)
          admsXml = QDir::toNativeSeparators(admsXml+"/"+"admsXml.exe");
    #else
          admsXml = QDir::toNativeSeparators(admsXml+"/"+"admsXml");
    #endif

          QString workDir = QucsSettings.QucsWorkDir.absolutePath();

          qDebug() << "App path : " << qApp->applicationDirPath();
          qDebug() << "workdir"  << workDir;
          qDebug() << "workspacedir"  << QucsSettings.qucsWorkspaceDir.absolutePath();

          vaFile = QucsSettings.QucsWorkDir.filePath(fileBase()+".va");

          QStringList Arguments;
          Arguments << QDir::toNativeSeparators(vaFile)
                    << "-I" << QDir::toNativeSeparators(include.absolutePath())
                    << "-e" << QDir::toNativeSeparators(include.absoluteFilePath("qucsMODULEguiJSONsymbol.xml"))
                    << "-A" << "dyload";

    //      QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    //      env.insert("PATH", env.value("PATH") );

          QFile file(admsXml);
          if ( !file.exists() ){
            QMessageBox::critical(this, tr("Error"),
                                  tr("Program admsXml not found: %1\n\n"
                                      "Set the admsXml location on the application settings.").arg(admsXml));
            return -1;
          }

          qDebug() << "Command: " << admsXml << Arguments.join(" ");

          // need to cd into project to run admsXml?
          QDir::setCurrent(workDir);

          QProcess builder;
          builder.setProcessChannelMode(QProcess::MergedChannels);

          builder.start(admsXml, Arguments);


          // how to capture [warning]? need to modify admsXml?
          // TODO put stdout, stderr into a dock window, not messagebox
          if (!builder.waitForFinished()) {
            QString cmdString = QStringLiteral("%1 %2\n\n").arg(admsXml, Arguments.join(" "));
            cmdString = cmdString + builder.errorString();
            QMessageBox::critical(this, tr("Error"), cmdString);
          }
          else {
            QString cmdString = QStringLiteral("%1 %2\n\n").arg(admsXml, Arguments.join(" "));
            cmdString = cmdString + builder.readAll();
            QMessageBox::information(this, tr("Status"), cmdString);
          }
      }



      // _props.json and _sym.json in one object, _symbol.json - next to
      // this symbol, where the two were written. This is an auxiliary
      // export: the document itself is already written, so a problem here
      // is reported but does not fail the save.
      const QString base = QFileInfo(a_DocName).absolutePath() + QDir::separator() + fileBase();
      QFile f1(base + "_props.json");
      QFile f2(base + "_sym.json");
      QFile f3(base + "_symbol.json");
      QString why1, why2;
      const QJsonObject props = f1.open(QIODevice::ReadOnly) ? qucs_s::vamodule::parseJson(f1.readAll(), &why1) : QJsonObject();
      const QJsonObject symbol = f2.open(QIODevice::ReadOnly) ? qucs_s::vamodule::parseJson(f2.readAll(), &why2) : QJsonObject();
      if (props.isEmpty() || symbol.isEmpty()) {
        QMessageBox::warning(this, tr("Warning"),
                             tr("Cannot read the generated symbol JSON files.") + "\n" + why1 + "\n" + why2);
      } else if (!f3.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(this, tr("Warning"),
                             tr("Cannot write %1.").arg(f3.fileName()));
      } else {
        f3.write(QJsonDocument(qucs_s::vamodule::merged(props, symbol)).toJson(QJsonDocument::Indented));
      }

      // TODO choose icon, default to something or provided png

    } // if DataDisplay va
  } // if suffix .sym

  return 0;
}

// -------------------------------------------------------------
Component* Schematic::libraryExport() const
{
  for (Component* c : a_DocComps)
    if (LibraryExport::is(c)) return c;
  return nullptr;
}

LibrarySettings Schematic::heldLibrarySettings() const
{
  const Component* part = libraryExport();
  return part != nullptr ? LibraryExport::settingsOf(part) : a_library;
}

LibrarySettings Schematic::librarySettings() const
{
  const Component* part = libraryExport();
  if (part == nullptr) return a_library;
  // Off, it holds them for when it is on again.
  return part->isActive == COMP_IS_ACTIVE ? LibraryExport::settingsOf(part) : LibrarySettings{};
}

void Schematic::setLibrarySettings(const LibrarySettings& s)
{
  if (Component* part = libraryExport()) {
    LibraryExport::setSettings(part, s);
    recreateComponent(part);   // (its texts, as a property dialog leaves them)
  } else {
    a_library = s;
  }
}

void Schematic::setAlwaysLoadOSDI(bool value)
{
  LibrarySettings s = heldLibrarySettings();
  s.alwaysLoadOSDI = value;
  setLibrarySettings(s);
}

void Schematic::setModelCards(const QString& cards)
{
  LibrarySettings s = heldLibrarySettings();
  s.modelCards = cards;
  setLibrarySettings(s);
}

void Schematic::setAlwaysModelCards(bool value)
{
  LibrarySettings s = heldLibrarySettings();
  s.alwaysModelCards = value;
  setLibrarySettings(s);
}

bool Schematic::libraryGroundPin() const
{
  return librarySettings().groundPinFor(QucsSettings.LibraryGroundPin);
}

QString Schematic::refusedLibraryExport(const Component* c) const
{
  if (!LibraryExport::is(c)) return QString();
  for (const Component* other : a_DocComps)
    if (other != c && LibraryExport::is(other))
      return QObject::tr("%1 holds this schematic's library settings already: one Library Export a schematic (double-click "
                         "it to change them)").arg(other->Name);
  return QString();
}

QString Schematic::settleLibrarySettings()
{
  Component* part = libraryExport();
  if (part == nullptr || a_library.isDefault()) return QString();
  QString done;
  if (LibraryExport::settingsOf(part).isDefault()) {
    LibraryExport::setSettings(part, a_library);
    recreateComponent(part);
    done = QObject::tr("%1 took this schematic's Document Settings > Library: it holds them now").arg(part->Name);
  } else {
    done = QObject::tr("%1's settings replace this schematic's Document Settings > Library: it holds them now (undo "
                       "brings those back)").arg(part->Name);
  }
  a_library = {};
  return done;
}

// -------------------------------------------------------------
QString Schematic::modelCardsOf(const QString& text, QStringList* rejected)
{
  static const QRegularExpression card(QStringLiteral("^\\.model\\s+\\S+\\s+\\S"), QRegularExpression::CaseInsensitiveOption);
  QString cards;
  bool inCard = false;   // (a + line goes on with a card)
  const QStringList lines = text.split(QLatin1Char('\n'));
  for (int n = 0; n < lines.size(); ++n) {
    const QString line = lines.at(n).trimmed();
    if (line.isEmpty()) continue;
    if (line.startsWith(QLatin1Char('*'))) cards += line + QLatin1Char('\n');
    else if (card.match(line).hasMatch() || (inCard && line.startsWith(QLatin1Char('+')))) {
      cards += line + QLatin1Char('\n');
      inCard = true;
    } else {
      if (rejected != nullptr) *rejected << QStringLiteral("%1: %2").arg(n + 1).arg(line);
      inCard = false;
    }
  }
  return cards;
}

// -------------------------------------------------------------
bool Schematic::loadProperties(QTextStream *stream)
{
  bool ok = true;
  QString Line, cstr, nstr;
  a_library = {};   // (written only when set)
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if(Line.startsWith("</")) return true;  // field end ?
    Line = Line.trimmed();
    if(Line.isEmpty()) continue;

    if(Line.at(0) != '<') {
      misc::reportError(QObject::tr("Format Error:\nWrong property field limiter!"));
      return false;
    }
    if(Line.at(Line.length()-1) != '>') {
      misc::reportError(QObject::tr("Format Error:\nWrong property field limiter!"));
      return false;
    }
    Line = Line.mid(1, Line.length()-2);   // cut off start and end character

    cstr = Line.section('=',0,0);    // property type
    nstr = Line.section('=',1,1);    // property value
    if(cstr == "View") {
      a_fileView = QLatin1Char('<') + Line + QLatin1Char('>');   // (written back as it is)
      a_ViewX1 = nstr.section(',',0,0).toInt(&ok); if(ok) {
      a_ViewY1 = nstr.section(',',1,1).toInt(&ok); if(ok) {
      a_ViewX2 = nstr.section(',',2,2).toInt(&ok); if(ok) {
      a_ViewY2 = nstr.section(',',3,3).toInt(&ok); if(ok) {
      a_Scale  = nstr.section(',',4,4).toDouble(&ok); if(ok) {
      a_tmpViewX1 = nstr.section(',',5,5).toInt(&ok); if(ok)
      a_tmpViewY1 = nstr.section(',',6,6).toInt(&ok); }}}}}
      // What a file says of its view, within reason: a plane within the
      // model's limits, corners in order, a scale that is a number.
      const QRect view = withinModelLimit(QRect(QPoint(std::min(a_ViewX1, a_ViewX2), std::min(a_ViewY1, a_ViewY2)),
                                                QPoint(std::max(a_ViewX1, a_ViewX2), std::max(a_ViewY1, a_ViewY2))));
      a_ViewX1 = view.left();
      a_ViewY1 = view.top();
      a_ViewX2 = view.right();
      a_ViewY2 = view.bottom();
      if (!std::isfinite(a_Scale) || a_Scale <= 0.0) a_Scale = 1.0;
      a_Scale = std::clamp(a_Scale, 0.1, 10.0);
      const QPoint symbolView = withinModelLimit(QPoint(a_tmpViewX1, a_tmpViewY1));
      a_tmpViewX1 = symbolView.x();
      a_tmpViewY1 = symbolView.y();
    }
    else if(cstr == "Grid") {
      setGridX(nstr.section(',',0,0).toInt(&ok)); if(ok) {
      setGridY(nstr.section(',',1,1).toInt(&ok)); if(ok) {
      if(nstr.section(',',2,2).toInt(&ok) == 0) a_GridOn = false;
      else a_GridOn = true; }}
    }
    else if(cstr == "DataSet") setDataSet(dataSetBeside(nstr, getDataSet()));   // (a name beside it, .dat)
    else if(cstr == "DataDisplay") setDataDisplay(nstr);
    else if(cstr == "OpenDisplay")
    if(nstr.toInt(&ok) == 0) a_SimOpenDpl = false;
    else a_SimOpenDpl = true;
    else if(cstr == "Script") a_Script = nstr;
    else if(cstr == "AlwaysLoadOSDI") a_library.alwaysLoadOSDI = nstr.trimmed() == QLatin1String("1");
    else if(cstr == "AlwaysModelCards") a_library.alwaysModelCards = nstr.trimmed() == QLatin1String("1");
    else if(cstr == "LibraryGroundPin")
      a_library.groundPin = nstr.trimmed() == QLatin1String("1") ? LibrarySettings::With : LibrarySettings::Without;
    else if(cstr == "ProbeSaves") a_probeSaves = nstr.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    else if(cstr == "ValuesAtMarker") {
      a_cursorValues = true;
      a_pendingCursorMarker = std::max(0, nstr.trimmed().toInt());
    }
    else if(cstr == "ModelCards") misc::convert2Unicode(a_library.modelCards = Line.section('=', 1));   // (a card has = in it)
    else if(cstr == "RunScript")
    if(nstr.toInt(&ok) == 0) a_SimRunScript = false;
    else a_SimRunScript = true;
    else if(cstr == "showFrame"){
        bool ok = false;
        int value = nstr.toInt(&ok);
        if (ok) {
            a_showFrame = static_cast<FrameSize>(value);
        } else {
            a_showFrame = FrameSize::None;  // Fallback
        }
    }else if(cstr == "FrameText0") misc::convert2Unicode(a_Frame_Text0 = nstr);
    else if(cstr == "FrameText1") misc::convert2Unicode(a_Frame_Text1 = nstr);
    else if(cstr == "FrameText2") misc::convert2Unicode(a_Frame_Text2 = nstr);
    else if(cstr == "FrameText3") misc::convert2Unicode(a_Frame_Text3 = nstr);
    else {
      misc::reportError(QObject::tr("Format Error:\nUnknown property: ")+cstr);
      return false;
    }
    if(!ok) {
      misc::reportError(QObject::tr("Format Error:\nNumber expected in property field!"));
      return false;
    }
  }

  misc::reportError(QObject::tr("Format Error:\n'Property' field is not closed!"));
  return false;
}

// ---------------------------------------------------
// Inserts a component without performing logic for wire optimization.
void Schematic::simpleInsertComponent(Component *c)
{
  c->setSchematic(this);   // see insertComponent()
  // connect every node of component
  for (Port *pp : c->Ports) {
    Node* pn = provideNode(c->cx + pp->x, c->cy + pp->y);

    pn->connect(c);  // connect schematic node to component node
    if (!pp->Type.isEmpty()) {
      pn->DType = pp->Type;
    }

    pp->Connection = pn;  // connect component node to schematic node
  }

  a_DocComps.push_back(c);
}

// -------------------------------------------------------------
bool Schematic::loadComponents(QTextStream *stream, std::list<Component*> *List)
{
  QString Line, cstr;
  Component *c;
  std::optional<IndexedInsertion> indexed;
  if (List == nullptr) indexed.emplace(this);
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if(Line.startsWith("</")) return true;
    Line = Line.trimmed();
    if(Line.isEmpty()) continue;

    // (Each value of a component line is in quotes; a quote inside one
    // is written '' - so its values are its quotes over two.)
    const qsizetype values = Line.count(QLatin1Char('"')) / 2;
    /// \todo enable user to load partial schematic, skip unknown components
    c = getComponentFromName(Line, this);
    if(!c) return false;
    // More values than its type took: the loader is positional, so one too
    // many in the middle has put every value after it in the wrong
    // property, and the last are dropped.
    if (values > c->Props.size())
      a_loadNotes << QObject::tr("%1 (%2) has %3 property values, its type %4 properties: the last %5 were left out - "
                                 "a value too many in the middle puts all after it in the wrong properties")
                         .arg(c->Name.isEmpty() ? c->Model : c->Name, c->Model).arg(values).arg(c->Props.size())
                         .arg(values - c->Props.size());
    else if (values > 0 && values < c->Props.size())
      a_loadShortNotes << QObject::tr("%1 (%2) has %3 property values for its type's %4: the last %5 took their defaults "
                                      "(one left out in the middle would put all after it in the wrong properties)")
                              .arg(c->Name.isEmpty() ? c->Model : c->Name, c->Model).arg(values).arg(c->Props.size())
                              .arg(c->Props.size() - values);

    if(List) {  // "paste" ?
      int z;
      for(z=c->Name.length()-1; z>=0; z--) // cut off number of component name
        if(!c->Name.at(z).isDigit()) break;
      c->Name = c->Name.left(z+1);
      List->push_back(c);
    }
    else  simpleInsertComponent(c);
  }

  misc::reportError(QObject::tr("Format Error:\n'Component' field is not closed!"));
  return false;
}

// -------------------------------------------------------------
// Inserts a wire without performing logic for optimizing.
void Schematic::simpleInsertWire(Wire *pw)
{
  Node* pn = provideNode(pw->P1());

  if(pw->P1() == pw->P2()) {
    pn->acquireLabel(pw->releaseLabel());   // wire with length zero are just node labels
    delete pw;           // delete wire because this is not a wire
    return;
  }
  pn->connect(pw);  // connect schematic node to component node
  pw->Port1 = pn;

  pn = provideNode(pw->P2());
  pn->connect(pw);  // connect schematic node to component node
  pw->Port2 = pn;

  a_DocWires.push_back(pw);
  if (a_insertionIndex != nullptr) {
    a_insertionIndex->add(pw);
  }
}

// -------------------------------------------------------------
bool Schematic::loadWires(QTextStream *stream, std::list<Element*> *List)
{
  Wire *w;
  QString Line;
  std::optional<IndexedInsertion> indexed;
  if (List == nullptr) {
    indexed.emplace(this);
    a_wireEndsJoined.clear();
    a_loadingWires = true;
  }
  const auto loaded = qScopeGuard([this] { a_loadingWires = false; });
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if(Line.startsWith("</")) {
      if (List == nullptr) {
        indexed.reset();
        joinWireEnds();
      }
      return true;
    }
    Line = Line.trimmed();
    if(Line.isEmpty()) continue;

    w = new Wire();
    if(!w->load(Line)) {
      misc::reportError(QObject::tr("Format Error:\nWrong 'wire' line format!"));
      delete w;
      return false;
    }

    // When this pointer is not null, "paste" operation is in progress.
    // In this case loaded elements must be placed in the list and not
    // into schematic.
    if(List) {

      // Special case: node label. It's stored as zero-length wire.
      // Only the label is kept, so it becomes "free" i.e. not having
      // a host element like wire or node. We must be careful to treat
      // such labels in a special way in other parts of the codebase.
      if (w->P1() == w->P2() && w->hasLabel()) {
        List->push_back(w->releaseLabel().release());
        delete w;
        continue;
      }

      List->push_back(w);

      // Label is also added to the list as *independent* element. This is
      // because items of this list a subject of moving, rotating, etc. and
      // label must be treated the same way.
      //
      // Think of the list as of "selected items" and it will instantly make
      // sense.
      //
      // Label ownership is still controlled by the host wire.
      if(w->hasLabel())  List->push_back(w->label());
    }
    else {
      simpleInsertWire(w);
    }
  }

  misc::reportError(QObject::tr("Format Error:\n'Wire' field is not closed!"));
  return false;
}

// -------------------------------------------------------------
bool Schematic::loadDiagrams(QTextStream *stream, std::list<Diagram*> *List)
{
  Diagram *d;
  QString Line, cstr;
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if(Line.startsWith("</")) return true;
    Line = Line.trimmed();
    if(Line.isEmpty()) continue;

    cstr = Line.section(' ',0,0);    // diagram type
         if(cstr == "<Rect") d = new RectDiagram();
    else if(cstr == "<Polar") d = new PolarDiagram();
    else if(cstr == "<Tab") d = new TabDiagram();
    else if(cstr == "<Smith") d = new SmithDiagram();
    else if(cstr == "<ySmith") d = new SmithDiagram(0,0,false);
    else if(cstr == "<PS") d = new PSDiagram();
    else if(cstr == "<SP") d = new PSDiagram(0,0,false);
    else if(cstr == "<Rect3D") d = new Rect3DDiagram();
    else if(cstr == "<Curve") d = new CurveDiagram();
    else if(cstr == "<Time") d = new TimingDiagram();
    else if(cstr == "<Truth") d = new TruthDiagram();
    else if(cstr == "<Histogram") d = new HistogramDiagram();
    else if(cstr == "<Stacked") d = new StackedDiagram();
    else if(cstr == "<PoleZero") d = new PoleZeroDiagram();
    else if(cstr == "<Bode") d = new BodeDiagram();
    else if(cstr == "<Nichols") d = new NicholsDiagram();
    else if(cstr == "<Spectrum") d = new SpectrumDiagram();
    else if(cstr == "<Bathtub") d = new BathtubDiagram();
    else if(cstr == "<LevelHistogram") d = new LevelHistogramDiagram();
    else if(cstr == "<Contour") d = new ContourDiagram();
    else if(cstr == "<Spectrogram") d = new SpectrogramDiagram();
    else if(cstr == "<Bars") d = new TornadoDiagram();
    else if(cstr == "<BoxPlot") d = new BoxPlotDiagram();
    else if(cstr == "<Constellation") d = new ConstellationDiagram();
    else if(cstr == "<Eye") d = new EyeDiagram();
    else {
      misc::reportError(QObject::tr("Format Error:\nUnknown diagram!"));
      return false;
    }

    if(!d->load(Line, stream)) {
      misc::reportError(QObject::tr("Format Error:\nWrong 'diagram' line format!"));
      delete d;
      return false;
    }
    List->push_back(d);
  }

  misc::reportError(QObject::tr("Format Error:\n'Diagram' field is not closed!"));
  return false;
}

// -------------------------------------------------------------
bool Schematic::loadPaintings(QTextStream *stream, std::list<Painting*> *List)
{
  Painting *p=0;
  QString Line, cstr;
  while(!stream->atEnd()) {
    Line = stream->readLine();
    if (Line.trimmed().isEmpty()) continue;

    if(Line.startsWith("</")) return true;

    Line = Line.trimmed();
    if(Line.isEmpty()) continue;
    if( (Line.at(0) != '<') || (Line.at(Line.length()-1) != '>')) {
      misc::reportError(QObject::tr("Format Error:\nWrong 'painting' line delimiter!"));
      return false;
    }
    Line = Line.mid(1, Line.length()-2);  // cut off start and end character

    cstr = Line.section(' ',0,0);    // painting type
         if(cstr == "Line") p = new GraphicLine();
    else if(cstr == "Bus") p = new BusPainting();
    else if(cstr == "EArc") p = new EllipseArc();
    else if(cstr == ".PortSym") p = new PortSymbol();
    else if(cstr == ".ID") p = new ID_Text();
    else if(cstr == "Text") p = new GraphicText();
    else if(cstr == "Rectangle") p = new qucs::Rectangle();
    else if(cstr == "Arrow") p = new Arrow();
    else if(cstr == "Ellipse") p = new qucs::Ellipse();
    else if(cstr == "ImagePainting") p = new ImagePainting();
    else if(cstr == "Polyline") p = new PolylinePainting();
    else if((p = Painting::newNamed(cstr)) != nullptr) {}   // the shapes, a dimension, a formula
    else {
      misc::reportError(QObject::tr("Format Error:\nUnknown painting!"));
      return false;
    }

    if(!p->load(Line)) {
      misc::reportError(QObject::tr("Format Error:\nWrong 'painting' line format!"));
      delete p;
      return false;
    }
    List->push_back(p);
  }

  misc::reportError(QObject::tr("Format Error:\n'Painting' field is not closed!"));
  return false;
}

/*!
 * \brief Schematic::loadDocument tries to load a schematic document.
 * \return true/false in case of success/failure
 */
bool Schematic::loadDocument()
{
  QFile file(a_DocName);
  if(!misc::isPlainFile(a_DocName) || !file.open(QIODevice::ReadOnly)) {
    /// \todo implement unified error/warning handling GUI and CLI
    if (QucsMain != nullptr)
      misc::reportError(QObject::tr("Cannot load document: ")+a_DocName);
    else
      qCritical() << "Schematic::loadDocument:"
                  << QObject::tr("Cannot load document: ")+a_DocName;
    return false;
  }

  // Keep reference to source file (the schematic file)
  setFileInfo(a_DocName);
  QTextStream stream(&file);
  return readDocument(stream);
}

bool Schematic::loadDocumentText(const QString& text)
{
  QString copy = text;
  QTextStream stream(&copy, QIODevice::ReadOnly);
  return readDocument(stream);
}

bool Schematic::readDocument(QTextStream& stream)
{
  a_loadNotes.clear();
  a_loadShortNotes.clear();
  a_fileView.clear();

  QString Line;

  // read header **************************
  do {
    if(stream.atEnd()) {
      return true;
    }

    Line = stream.readLine();
  } while(Line.isEmpty());

  if(Line.left(16) != "<Qucs Schematic ") {  // wrong file type ?
    misc::reportError(QObject::tr("Wrong document type: ")+a_DocName);
    return false;
  }

  Line = Line.mid(16, Line.length()-17);
  if(!misc::checkVersion(Line)) { // wrong version number ?
    if (QucsMain == nullptr || misc::ErrorCapture::active()) {
      // Command line, tests and Claude's tools: nobody can answer a dialog,
      // and a modal box would block forever. Warn and try to open the file
      // anyway (a tool's answer says so).
      qWarning() << "Schematic::loadDocument:"
                 << QObject::tr("Wrong document version") << Line
                 << "in" << a_DocName << "- trying to open it anyway";
      if (misc::ErrorCapture::active())
        misc::reportError(QObject::tr("%1 was saved by Qucs-S %2, which this version may not read in full: opened anyway.")
                              .arg(QFileInfo(a_DocName).fileName(), Line));
    } else {
      QMessageBox::StandardButton result;
      result = QMessageBox::warning(nullptr,
                                    QObject::tr("Warning"),
                                    QObject::tr("Wrong document version \n") +
                                                a_DocName + "\n" +
                                    QObject::tr("Try to open it anyway?"),
                                    QMessageBox::Yes|QMessageBox::No);

      if (result==QMessageBox::No) {
          return false;
      }
    }

    //misc::reportError(// QObject::tr("Wrong document version: ")+Line);
  }

  // read content *************************
  while(!stream.atEnd()) {
    Line = stream.readLine();
    Line = Line.trimmed();
    if(Line.isEmpty()) continue;

    if(Line == "<Symbol>") {
      if (!loadPaintings(&stream, &a_SymbolPaints)) {
        return false;
      }
    }
    else
    if(Line == "<Properties>") {
      if(!loadProperties(&stream)) return false; }
    else
    if(Line == "<Components>") {
      if(!loadComponents(&stream)) return false; }
    else
    if(Line == "<Wires>") {
      if(!loadWires(&stream)) return false; }
    else
    if(Line == "<Diagrams>") {
      if (!loadDiagrams(&stream, &a_DocDiags)) return false;
    }
    else
    if(Line == "<Paintings>") {
      if (!loadPaintings(&stream, &a_DocPaints)) return false;
    }
    else {
       qDebug() << Line;
       misc::reportError(QObject::tr("File Format Error:\nUnknown field!"));
      return false;
    }
  }

  // The marker the values at the marker follow, by its number.
  if (a_pendingCursorMarker > 0) {
    int k = 0;
    for (const Diagram *d : a_DocDiags)
      for (const Marker *m : d->markers())
        if (++k == a_pendingCursorMarker) a_cursorMarker = m;
    a_pendingCursorMarker = 0;
  }
  // A file with both a Library Export and library settings of its own (not
  // one saved so): the part holds them.
  settleLibrarySettings();

  return true;
}

// -------------------------------------------------------------
// Creates a Qucs file format (without document properties) in the returning
// string. This is used to save state for undo operation.
QString Schematic::createUndoString(char Op)
{
  // Build element document.
  QString s;
  s.reserve(a_lastUndoSize + a_lastUndoSize / 16 + 1024);
  // Its Document Settings > Library on the first line, after the two
  // characters: placing a Library Export moves them into it, and undoing
  // that brings them back (rebuild()).
  s = QStringLiteral("  ") + libraryUndoText(a_library) + QStringLiteral("\n");
  s.replace(0,1,Op);
  for(auto* pc : a_DocComps)
    s += pc->save()+"\n";
  s += "</>\n";  // short end flag

  for(auto* pw : a_DocWires)
    s += pw->save()+"\n";
  // save all labeled nodes as wires
  for(Node *pn : a_DocNodes)
    if(pn->hasLabel()) s += pn->label()->save()+"\n";
  s += "</>\n";

  for(auto* pd : a_DocDiags)
    s += pd->save()+"\n";
  s += "</>\n";

  for(auto* pp : a_DocPaints)
    s += "<"+pp->save()+">\n";
  s += "</>\n";

  a_lastUndoSize = s.size();
  return s;
}

// -------------------------------------------------------------
// Same as "createUndoString(char Op)" but for symbol edit mode.
QString Schematic::createSymbolUndoString(char Op)
{

  // Build element document.
  QString s = "  \n";
  s.replace(0,1,Op);
  s += "</>\n";  // short end flag for components
  s += "</>\n";  // short end flag for wires
  s += "</>\n";  // short end flag for diagrams

  for(auto* pp : a_SymbolPaints)
    s += "<"+pp->save()+">\n";
  s += "</>\n";

  return s;
}

// -------------------------------------------------------------
// Is quite similar to "loadDocument()" but with less error checking.
// Used for "undo" function.
bool Schematic::rebuild(QString *s)
{
  // The rulers' diagrams as they are (each made anew below, with a serial
  // of its own): each found again after - the one saved alike, else the
  // one in its place of the same kind. (A ruler measures values: kept on
  // its diagram moved or resized.)
  struct RulersOn {
    quint64 serial;
    std::size_t index;
    QString name, text;
  };
  std::vector<RulersOn> rulersOn;
  if (!a_plotRulers.isEmpty()) {
    std::size_t index = 0;
    for (Diagram* d : a_DocDiags) {
      if (std::any_of(a_plotRulers.cbegin(), a_plotRulers.cend(), [d](const PlotRuler& r) { return r.diagram == d->serial(); }))
        rulersOn.push_back({d->serial(), index, d->Name, d->save()});
      ++index;
    }
  }

  deleteAllElements();	// delete whole document

  QString Line;
  QTextStream stream(s, QIODevice::ReadOnly);
  Line = stream.readLine();  // identity byte, and the Document Settings > Library
  if (const std::optional<LibrarySettings> library = libraryFromUndoText(Line.mid(2))) a_library = *library;

  // read content *************************
  const bool ok = loadComponents(&stream)
               && loadWires(&stream)
               && loadDiagrams(&stream, &a_DocDiags)
               && loadPaintings(&stream, &a_DocPaints);

  if (!rulersOn.empty()) {
    const std::vector<Diagram*> now(a_DocDiags.begin(), a_DocDiags.end());
    std::vector<QString> texts(now.size());
    for (std::size_t k = 0; k < now.size(); ++k) texts[k] = now[k]->save();
    std::vector<bool> taken(now.size(), false);
    std::vector<quint64> to(rulersOn.size(), 0);   // (0: no diagram's)
    const auto take = [&](std::size_t w, std::size_t k) {
      taken[k] = true;
      to[w] = now[k]->serial();
    };
    // (Each pass for every ruler before the next: one's search anywhere
    // takes no diagram another finds in its own place - two saved alike.)
    for (std::size_t w = 0; w < rulersOn.size(); ++w) {
      const RulersOn& was = rulersOn[w];
      if (was.index < now.size() && !taken[was.index] && texts[was.index] == was.text) take(w, was.index);
    }
    for (std::size_t w = 0; w < rulersOn.size(); ++w) {
      const RulersOn& was = rulersOn[w];
      for (std::size_t k = 0; k < now.size() && to[w] == 0; ++k)
        if (!taken[k] && texts[k] == was.text) take(w, k);
    }
    for (std::size_t w = 0; w < rulersOn.size(); ++w) {
      const RulersOn& was = rulersOn[w];
      if (to[w] == 0 && was.index < now.size() && !taken[was.index] && now[was.index]->Name == was.name) take(w, was.index);
    }
    for (PlotRuler& r : a_plotRulers) {
      quint64 serial = 0;
      for (std::size_t w = 0; w < rulersOn.size(); ++w)
        if (rulersOn[w].serial == r.diagram) serial = to[w];
      r.diagram = serial;
    }
  }
  // (Those found on none gone - now, not at the next change: restore()
  // makes none.)
  dropGoneRulers();

  // Whoever cached pointers into the old document must let go of them now.
  ++a_sceneGeneration;
  edited();
  emit signalDocumentRebuilt(this);
  return ok;
}

// -------------------------------------------------------------
// Same as "rebuild(QString *s)" but for symbol edit mode.
bool Schematic::rebuildSymbol(QString *s)
{
  deleteSymbolPaintings();	// delete whole document

  QString Line;
  QTextStream stream(s, QIODevice::ReadOnly);
  Line = stream.readLine();  // skip identity byte

  // read content *************************
  Line = stream.readLine();  // skip components
  Line = stream.readLine();  // skip wires
  Line = stream.readLine();  // skip diagrams

  const bool ok = loadPaintings(&stream, &a_SymbolPaints);

  ++a_sceneGeneration;
  edited();
  emit signalDocumentRebuilt(this);
  return ok;
}


// ***************************************************************
// *****                                                     *****
// *****             Functions to create netlist             *****
// *****                                                     *****
// ***************************************************************

void Schematic::createNodeSet(QStringList& Collect, int& countInit,
          Conductor *pw, Node *p1)
{
  if(pw->hasLabel())
    if(!pw->label()->initValue.isEmpty())
      Collect.append("NodeSet:NS" + QString::number(countInit++) + " " +
                     p1->Name + " U=\"" + pw->label()->initValue + "\"");
}

// ---------------------------------------------------
void Schematic::throughAllNodes(bool User, QStringList& Collect,
        int& countInit)
{
  int z=0;

  for(Node* pn : a_DocNodes) {
    if(pn->Name.isEmpty() == User) {
      continue;  // already named ?
    }
    if(!User) {
      if(a_isAnalog)
        pn->Name = "_net";
      else
        pn->Name = "net_net";   // VHDL names must not begin with '_'
      pn->Name += QString::number(z++);  // create numbered node name
    }
    else if(pn->State) {
      continue;  // already worked on
    }

    if(a_isAnalog) createNodeSet(Collect, countInit, pn, pn);

    pn->State = 1;
    propagateNode(Collect, countInit, pn);
  }
}

// ---------------------------------------------------
// A subcircuit's pin is netlisted as the net its port sits on, so a net
// with no label of its own would reach the .SUBCKT line as "_net7". Give
// it the name of the port instead - the name the symbol writes beside
// that pin - unless something else on the schematic already answers to
// it, which would join two nets that are not connected.
//
// Runs after the labelled nets have been propagated, so a port whose node
// is still unnamed is on a net without a label anywhere.
void Schematic::nameUnlabelledPortNets(QStringList& Collect, int& countInit)
{
  // What a netlist may call a node. A component name is normally this
  // already; one that is not keeps the generated name.
  static const QRegularExpression plainName("^[A-Za-z_][A-Za-z0-9_]*$");

  // Names as a simulator reads them: SPICE (and VHDL) without case - a
  // port P1 beside a net labelled p1 was one node to ngspice.
  QSet<QString> taken;
  for (Node* pn : a_DocNodes)
    if (!pn->Name.isEmpty()) taken.insert(pn->Name.toLower());

  for (Component* pc : a_DocComps) {
    if (pc->Model != "Port") continue;
    if (pc->isActive != COMP_IS_ACTIVE) continue;
    if (pc->Ports.isEmpty()) continue;

    Node* pn = pc->Ports.first()->Connection;
    if (pn == nullptr || !pn->Name.isEmpty()) continue;

    if (!plainName.match(pc->Name).hasMatch()) continue;
    // Not ground's name (a port called gnd made its pin the global node 0
    // inside, whatever the parent wired to it), nor a generated one.
    static const QRegularExpression generated("^_?net\\d+$", QRegularExpression::CaseInsensitiveOption);
    if (pc->Name.compare(QLatin1String("gnd"), Qt::CaseInsensitive) == 0 || generated.match(pc->Name).hasMatch()) continue;
    // VHDL names must not begin with '_', as elsewhere in the netlister
    const QString name = a_isAnalog ? pc->Name : "net" + pc->Name;
    if (taken.contains(name.toLower())) continue;

    pn->Name = name;
    taken.insert(name.toLower());
    if (a_isAnalog) createNodeSet(Collect, countInit, pn, pn);
    pn->State = 1;
    propagateNode(Collect, countInit, pn);
  }
}

// ----------------------------------------------------------
// Checks whether this file is a qucs file and whether it is an subcircuit.
// It returns the number of subcircuit ports.
int Schematic::testFile(const QString& DocName)
{
  // (The Project panel asks this of each .sch as a project opens, on the GUI
  // thread, and a project can be anyone's: a pipe of that name would stop the
  // program for good, each time the project opens again, and a device with no
  // end fill the memory. And no schematic is this long.)
  constexpr qint64 kMostRead = qint64(256) << 20;
  if(!misc::isPlainFile(DocName) || QFileInfo(DocName).size() > kMostRead) return -1;
  QFile file(DocName);
  if(!file.open(QIODevice::ReadOnly)) {
    return -1;
  }

  QString Line;
  // .........................................
  // To strongly speed up the file read operation the whole file is
  // read into the memory in one piece.
  QTextStream ReadWhole(&file);
  QString FileString = ReadWhole.readAll();
  file.close();
  QTextStream stream(&FileString, QIODevice::ReadOnly);


  // read header ........................
  do {
    if(stream.atEnd()) {
      file.close();
      return -2;
    }
    Line = stream.readLine();
    Line = Line.trimmed();
  } while(Line.isEmpty());

  if(Line.left(16) != "<Qucs Schematic ") {  // wrong file type ?
    file.close();
    return -3;
  }

  Line = Line.mid(16, Line.length()-17);
  if(!misc::checkVersion(Line)) { // wrong version number ?
      if (!QucsSettings.IgnoreFutureVersion) {
          file.close();
          return -4;
      }
    //file.close();
    //return -4;
  }

  // read content ....................
  while(!stream.atEnd()) {
    Line = stream.readLine();
    if(Line == "<Components>") break;
  }

  int z=0;
  while(!stream.atEnd()) {
    Line = stream.readLine();
    if(Line == "</Components>") {
      file.close();
      return z;       // return number of ports
    }

    Line = Line.trimmed();
    QString s = Line.section(' ',0,0);    // component type
    if(s == "<Port") z++;
  }
  return -5;  // component field not closed
}

// ---------------------------------------------------
// Collects the signal names for digital simulations.
void Schematic::collectDigitalSignals(void)
{
  for(auto* pn : a_DocNodes) {
    DigMap::Iterator it = a_Signals.find(pn->Name);
    if(it == a_Signals.end()) { // avoid redeclaration of signal
      a_Signals.insert(pn->Name, DigSignal(pn->Name, pn->DType));
    } else if (!pn->DType.isEmpty()) {
      it.value().Type = pn->DType;
    }
  }
}

// ---------------------------------------------------
// Propagates the given node to connected component ports.
void Schematic::propagateNode(QStringList& Collect,
              int& countInit, Node* start_node)
{
  bool setName=false;
  std::list<Node*> Cons;

  Cons.push_back(start_node);
  for(auto it = Cons.begin(); it != Cons.end(); it++) {
    auto* node = *it;

    for (auto* wire : node->wires()) {
      if (node != wire->Port1) {
        if (wire->Port1->Name.isEmpty()) {
          wire->Port1->Name = start_node->Name;
          wire->Port1->State = 1;
          Cons.push_back(wire->Port1);
          setName = true;
        }
      }
      else {
        if (wire->Port2->Name.isEmpty()) {
          wire->Port2->Name = start_node->Name;
          wire->Port2->State = 1;
          Cons.push_back(wire->Port2);
          setName = true;
        }
      }

      if (setName) {
        if (a_isAnalog) createNodeSet(Collect, countInit, wire, start_node);
          setName = false;
      }

    }
  }
  Cons.clear();
}

#include <iostream>

/*!
 * \brief Schematic::throughAllComps
 * Goes through all schematic components and allows special component
 * handling, e.g. like subcircuit netlisting.
 * \param stream is a pointer to the text stream used to collect the netlist
 * \param countInit is the reference to a counter for nodesets (initial conditions)
 * \param Collect is the reference to a list of collected nodesets
 * \param ErrText is pointer to the QPlainTextEdit used for error messages
 * \param NumPorts counter for the number of ports
 * \return true in case of success (false otherwise)
 */
bool Schematic::throughAllComps(QTextStream *stream, int& countInit,
                   QStringList& Collect, QPlainTextEdit *ErrText, int NumPorts)
{
  bool r;
  QString s;

  // give the ground nodes the name "gnd", and insert subcircuits etc.
  for (auto* pc : a_DocComps) {

    if(pc->isActive != COMP_IS_ACTIVE) continue;

    if(pc->Model == "CMD") continue; // Skip "system command" component. It must not go to the simulation backend

    // check analog/digital typed components
    if(a_isAnalog) {
      if((pc->Type & isAnalogComponent) == 0) {
        ErrText->appendPlainText(QObject::tr("ERROR: Component \"%1\" has no analog model.").arg(pc->Name));
        return false;
      }
    } else {
      if((pc->Type & isDigitalComponent) == 0) {
        ErrText->appendPlainText(QObject::tr("ERROR: Component \"%1\" has no digital model.").arg(pc->Name));
        return false;
      }
    }

    // handle ground symbol
    if(pc->Model == "GND") {
      pc->Ports.first()->Connection->Name = "gnd";
      continue;
    }

    // handle subcircuits
    if(pc->Model == "Sub")
    {
      int i;
      // tell the subcircuit it belongs to this schematic
      pc->setSchematic (this);
      if (pc->Props.first()->Value.trimmed().isEmpty()) {
        ErrText->appendPlainText(QObject::tr("ERROR: No file name in subcircuit component \"%1\".").arg(pc->Name));
        return false;
      }
      QString f = pc->getSubcircuitFile();
      SubMap::Iterator it = FileList.find(f);
      if(it != FileList.end())
      {
        if (!it.value().PortTypes.isEmpty())
        {
          i = 0;
          // apply in/out signal types of subcircuit (two ports of one
          // number give fewer types than the instance has pins: the
          // rest keep theirs - indexing past them crashed)
          for (Port *pp : pc->Ports)
          {
            if (i >= it.value().PortTypes.size()) break;
            pp->Type = it.value().PortTypes[i];
            pp->Connection->DType = pp->Type;
            i++;
          }
        }
        continue;   // insert each subcircuit just one time
      }

      // The subcircuit has not previously been added
      SubFile sub = SubFile("SCH", f);
      FileList.insert(f, sub);


      // load subcircuit schematic
      s = pc->Props.first()->Value;
      Schematic *d = new Schematic(0, pc->getSubcircuitFile());
      if(!d->loadDocument())      // load document if possible
      {
          delete d;
          /// \todo implement error/warning message dispatcher for GUI and CLI modes.
          QString message = QObject::tr("ERROR: Cannot load subcircuit \"%1\".").arg(s);
          if (QucsMain != nullptr) // GUI is running
            ErrText->appendPlainText(message);
          else // command line
            qCritical() << "Schematic::throughAllComps" << message;
          return false;
      }
      d->a_DocName = s;
      d->a_isVerilog = a_isVerilog;
      d->a_isAnalog = a_isAnalog;
      d->a_creatingLib = a_creatingLib;
      d->a_libraryScratch = a_libraryScratch;
      r = d->createSubNetlist(stream, countInit, Collect, ErrText, NumPorts);
      if (r)
      {
        i = 0;
        // save in/out signal types of subcircuit
        for (Port *pp : pc->Ports)
        {
            if (i >= d->a_PortTypes.size()) break;   // (see above)
            pp->Type = d->a_PortTypes[i];
            pp->Connection->DType = pp->Type;
            i++;
        }
        sub.PortTypes = d->a_PortTypes;
        FileList.insert(f,sub);
        //FileList.replace(f, sub);
      }
      delete d;
      if(!r)
      {
        return false;
      }
      continue;
    } // if(pc->Model == "Sub")

    if(LibComp* lib = dynamic_cast</*const*/LibComp*>(pc)) {
      if(a_creatingLib) {
        // Its Qucs model into a file of its own (setLibraryScratch()), which
        // the new library takes in as a subcircuit's - left out, a part of
        // the library placing it named a subcircuit Qucsator had no
        // definition of.
        const QString key = pc->getSubcircuitFile() + "/" + pc->Props.at(1)->Value;
        if (a_isAnalog && !a_libraryScratch.isEmpty()) {
          if (FileList.find(key) != FileList.end()) continue;   // once
          const QString base = QDir(a_libraryScratch).filePath(LibComp::subcircuitName(pc->Props.at(0)->Value, pc->Props.at(1)->Value));
          QFile file(base + ".lst");
          QStringList includes;   // (read for it alone)
          bool written = file.open(QIODevice::WriteOnly);
          if (written) {
            QTextStream model(&file);
            written = lib->createSubNetlist(&model, includes, 1);
          }
          if (!written) {
            ErrText->appendPlainText(QObject::tr("ERROR: \"%1\": Cannot load library component \"%2\" from \"%3\"")
                                         .arg(pc->Name, pc->Props.at(1)->Value, pc->getSubcircuitFile()));
            return false;
          }
          FileList.insert(key, SubFile("SCH", base));
          continue;
        }
        ErrText->appendPlainText(
        QObject::tr("WARNING: Skipping library component \"%1\".").
        arg(pc->Name));
        continue;
      }
      QString scfile = pc->getSubcircuitFile();
      s = scfile + "/" + pc->Props.at(1)->Value;
      SubMap::Iterator it = FileList.find(s);
      if(it != FileList.end())
        continue;   // insert each library subcircuit just one time
      FileList.insert(s, SubFile("LIB", s));

      unsigned whatisit = a_isAnalog?1:(a_isVerilog?4:2);
      if(a_isAnalog) {
        if (QucsSettings.DefaultSimulator!=spicecompat::simQucsator) {
            if (QucsSettings.DefaultSimulator==spicecompat::simXyce)
                whatisit = 16;
            else whatisit = 8;
        } else whatisit = 1;
      }
      r = lib->createSubNetlist(stream, Collect, whatisit);

      if(!r) {
        ErrText->appendPlainText(
        QObject::tr("ERROR: \"%1\": Cannot load library component \"%2\" from \"%3\"").
        arg(pc->Name, pc->Props.at(1)->Value, scfile));
        return false;
      }
      continue;
    }

    // handle SPICE subcircuit components
    if(pc->Model == "SPICE") {
      s = pc->Props.first()->Value;
      // tell the spice component it belongs to this schematic
      pc->setSchematic (this);
      if(s.isEmpty()) {
        ErrText->appendPlainText(QObject::tr("ERROR: No file name in SPICE component \"%1\".").
                        arg(pc->Name));
        return false;
      }
      QString f = pc->getSubcircuitFile();
      SubMap::Iterator it = FileList.find(f);
      if(it != FileList.end())
        continue;   // insert each spice component just one time
      FileList.insert(f, SubFile("CIR", f));

      SpiceFile *sf = (SpiceFile*)pc;
      if (QucsSettings.DefaultSimulator != spicecompat::simQucsator)
          r = sf->createSpiceSubckt(stream);
      else r = sf->createSubNetlist(stream);
      ErrText->appendPlainText(sf->getErrorText());
      if(!r){
        return false;
      }
      continue;
    }

    if (pc->Model == "SPfile" &&
        QucsSettings.DefaultSimulator == spicecompat::simNgspice) {
        QString f = pc->getSubcircuitFile();
        QString sub_name = "Sub_" + pc->Model + "_" + pc->Name;
        S2Spice *conv = new S2Spice();
        conv->setFile(f);
        conv->setDeviceName(sub_name);
        bool r = conv->convertTouchstone(stream);
        QString msg = conv->getErrText();
        if (!r) {
            QMessageBox::warning(this,tr("Netlist error"), msg);
            return false;
        } else if (!msg.isEmpty()) {
            QMessageBox::warning(this,tr("S2Spice warning"), msg);
        }
        delete conv;
    }

    // handle digital file subcircuits
    if(pc->Model == "VHDL" || pc->Model == "Verilog") {
      if(a_isVerilog && pc->Model == "VHDL")
        continue;
      if(!a_isVerilog && pc->Model == "Verilog")
        continue;
      s = pc->Props.front()->Value;
      if(s.isEmpty()) {
        ErrText->appendPlainText(QObject::tr("ERROR: No file name in %1 component \"%2\".").
          arg(pc->Model).
          arg(pc->Name));
        return false;
      }
      QString f = pc->getSubcircuitFile();
      SubMap::Iterator it = FileList.find(f);
      if(it != FileList.end())
        continue;   // insert each vhdl/verilog component just one time
      s = ((pc->Model == "VHDL") ? "VHD" : "VER");
      FileList.insert(f, SubFile(s, f));

      if(pc->Model == "VHDL") {
        VHDL_File *vf = (VHDL_File*)pc;
        r = vf->createSubNetlist(stream);
        ErrText->appendPlainText(vf->getErrorText());
        if(!r) {
          return false;
        }
      }
      if(pc->Model == "Verilog") {
        Verilog_File *vf = (Verilog_File*)pc;
        r = vf->createSubNetlist(stream);
        ErrText->appendPlainText(vf->getErrorText());
        if(!r) {
          return false;
        }
      }
      continue;
    }
  }
  return true;
}

// ---------------------------------------------------
// Follows the wire lines in order to determine the node names for
// each component. Output into "stream", NodeSets are collected in
// "Collect" and counted with "countInit".
// ---------------------------------------------------
// The nodes named so far (labels, the grounds' "gnd") joined as the
// schematic joins them - by wires, and labels of one name across the
// sheet - and each set of them named once: ground's name when a ground is
// on it, else the first of its labels in order (as Check Schematic names
// it, erc.cpp). Labels of the name dropped follow, wherever they are.
void Schematic::unifyNamedNets()
{
  QHash<const Node*, int> index;
  std::vector<int> up;
  for (Node* pn : a_DocNodes) {
    index.insert(pn, int(up.size()));
    up.push_back(int(up.size()));
  }
  const auto find = [&up](int i) {
    while (up[i] != i) i = up[i] = up[up[i]];
    return i;
  };
  const auto join = [&](const Node* a, const Node* b) {
    if (a == nullptr || b == nullptr || !index.contains(a) || !index.contains(b)) return;
    up[find(index.value(a))] = find(index.value(b));
  };
  for (Wire* pw : a_DocWires) join(pw->Port1, pw->Port2);
  QHash<QString, const Node*> byName;
  for (Node* pn : a_DocNodes) {
    if (pn->Name.isEmpty()) continue;
    if (const Node* first = byName.value(pn->Name)) join(pn, first);
    else byName.insert(pn->Name, pn);
  }
  // Each set's names; its name is ground's, else the least.
  const QString ground = QStringLiteral("gnd");   // (a ground's node, analog or not)
  QHash<int, QStringList> names;
  for (Node* pn : a_DocNodes)
    if (!pn->Name.isEmpty()) {
      QStringList& list = names[find(index.value(pn))];
      if (!list.contains(pn->Name)) list << pn->Name;
    }
  QHash<QString, QString> renamed;   // a name dropped -> the one kept
  for (auto it = names.begin(); it != names.end(); ++it) {
    QStringList& list = it.value();
    if (list.size() < 2) continue;
    std::sort(list.begin(), list.end());
    const QString kept = list.contains(ground) ? ground : list.first();
    for (const QString& n : std::as_const(list))
      if (n != kept) renamed.insert(n, kept);
  }
  if (renamed.isEmpty()) return;
  for (Node* pn : a_DocNodes)
    if (renamed.contains(pn->Name)) pn->Name = renamed.value(pn->Name);
}

bool Schematic::giveNodeNames(QTextStream *stream, int& countInit,
                   QStringList& Collect, QPlainTextEdit *ErrText, int NumPorts)
{
  // delete the node names
  for(Node *pn : a_DocNodes) {
    pn->State = 0;
    if(pn->hasLabel()) {
      if(a_isAnalog)
        pn->Name = pn->label()->Name;
      else
        pn->Name = "net" + pn->label()->Name;
    }
    else pn->Name = "";
  }

  // set the wire names to the connected node
  for(Wire *pw : a_DocWires)
    if(pw->hasLabel()) {
      if(a_isAnalog)
        pw->Port1->Name = pw->label()->Name;
      else  // avoid to use reserved VHDL words
        pw->Port1->Name = "net" + pw->label()->Name;
    }

  // go through components
  if(!throughAllComps(stream, countInit, Collect, ErrText, NumPorts)){
    fprintf(stderr, "Error: Could not go throughAllComps\n");
    return false;
  }

  // A net with two names - a label and a ground, two labels - is one
  // net: it gets one of them before they go round its wires, or each
  // part was netlisted on whichever reached its pin first (two nodes).
  unifyNamedNets();

  // work on named nodes first in order to preserve the user given names
  throughAllNodes(true, Collect, countInit);

  // a subcircuit port on a net that carries no label names that net, so
  // the pin of the .SUBCKT is called what the symbol shows beside it
  nameUnlabelledPortNets(Collect, countInit);

  // give names to the remaining (unnamed) nodes
  throughAllNodes(false, Collect, countInit);

  if(!a_isAnalog) // collect all node names for VHDL signal declaration
    collectDigitalSignals();

  return true;
}

// ---------------------------------------------------
bool Schematic::createLibNetlist(QTextStream *stream, QPlainTextEdit *ErrText,
          int NumPorts)
{
  int countInit = 0;
  QStringList Collect;
  Collect.clear();
  FileList.clear();
  a_Signals.clear();
  // Apply node names and collect subcircuits and file include
  a_creatingLib = true;
  if(!giveNodeNames(stream, countInit, Collect, ErrText, NumPorts)) {
    a_creatingLib = false;
    return false;
  }
  a_creatingLib = false;

  // Marking start of actual top-level subcircuit
  QString c;
  if(!a_isAnalog) {
    if (a_isVerilog)
      c = "///";
    else
      c = "---";
  }
  else c = "###";
  (*stream) << "\n" << c << " TOP LEVEL MARK " << c << "\n";

  // Emit subcircuit components
  createSubNetlistPlain(stream, ErrText, NumPorts);

  a_Signals.clear();  // was filled in "giveNodeNames()"
  return true;
}

//#define VHDL_SIGNAL_TYPE "bit"
//#define VHDL_LIBRARIES   ""
#define VHDL_SIGNAL_TYPE "std_logic"
#define VHDL_LIBRARIES   "\nlibrary ieee;\nuse ieee.std_logic_1164.all;\n"

// ---------------------------------------------------
void Schematic::createSubNetlistPlain(QTextStream *stream, QPlainTextEdit *ErrText,
                                      int NumPorts)
{
  int i, z;
  QString s;
  QStringList SubcircuitPortNames;
  QStringList SubcircuitPortTypes;
  QStringList InPorts;
  QStringList OutPorts;
  QStringList InOutPorts;
  QStringList::iterator it_name;
  QStringList::iterator it_type;

  // probably creating a library currently
  QTextStream * tstream = stream;
  QFile ofile;
  if(a_creatingLib) {
    QString f = misc::properAbsFileName(a_DocName) + ".lst";
    ofile.setFileName(f);
    if(!ofile.open(QIODevice::WriteOnly)) {
      ErrText->appendPlainText(tr("ERROR: Cannot create library file \"%s\".").arg(f));
      return;
    }
    tstream = new QTextStream(&ofile);
  }

  // collect subcircuit ports and sort their node names into
  // "SubcircuitPortNames"
  a_PortTypes.clear();
  for(auto* pc : a_DocComps) {
    if(pc->Model.at(0) == '.') { // no simulations in subcircuits
      ErrText->appendPlainText(
        QObject::tr("WARNING: Ignore simulation component in subcircuit \"%1\".").arg(a_DocName)+"\n");
      continue;
    }
    else if(pc->Model == "Port") {
      i = pc->Props.first()->Value.toInt();
      for(z=SubcircuitPortNames.size(); z<i; z++) { // add empty port names
        SubcircuitPortNames.append(" ");
        SubcircuitPortTypes.append(" ");
      }
      it_name = SubcircuitPortNames.begin();
      it_type = SubcircuitPortTypes.begin();
      for(int n=1;n<i;n++)
      {
        it_name++;
        it_type++;
      }
      (*it_name) = pc->Ports.first()->Connection->Name;
      DigMap::Iterator it = a_Signals.find(*it_name);
      if(it!=a_Signals.end())
        (*it_type) = it.value().Type;
      // propagate type to port symbol
      pc->Ports.first()->Connection->DType = *it_type;

      if(!a_isAnalog) {
        if (a_isVerilog) {
          a_Signals.remove(*it_name); // remove node name
          switch(pc->Props.at(1)->Value.isEmpty() ? '\0' : pc->Props.at(1)->Value.at(0).toLatin1()) {
            case 'a':
              InOutPorts.append(*it_name);
              break;
            case 'o':
              OutPorts.append(*it_name);
              break;
              default:
                InPorts.append(*it_name);
          }
        }
        else {
          // remove node name of output port
          a_Signals.remove(*it_name);
          switch(pc->Props.at(1)->Value.isEmpty() ? '\0' : pc->Props.at(1)->Value.at(0).toLatin1()) {
            case 'a':
              (*it_name) += " : inout"; // attribute "analog" is "inout"
              break;
            case 'o': // output ports need workaround
              a_Signals.insert(*it_name, DigSignal(*it_name, *it_type));
              (*it_name) = "net_out" + (*it_name);
              (*it_name) += " : " + pc->Props.at(1)->Value;
              break;
            default:
              (*it_name) += " : " + pc->Props.at(1)->Value;
          }
          (*it_name) += " " + ((*it_type).isEmpty() ?
          VHDL_SIGNAL_TYPE : (*it_type));
        }
      }
    }
  }

  // remove empty subcircuit ports (missing port numbers)
  for(it_name = SubcircuitPortNames.begin(),
      it_type = SubcircuitPortTypes.begin();
      it_name != SubcircuitPortNames.end(); ) {
    if(*it_name == " ") {
      it_name = SubcircuitPortNames.erase(it_name);
      it_type = SubcircuitPortTypes.erase(it_type);
    } else {
      a_PortTypes.append(*it_type);
      it_name++;
      it_type++;
    }
  }

  QString f = misc::properFileName(a_DocName);
  QString Type = misc::properName(f);




  if (QucsSettings.DefaultSimulator == spicecompat::simQucsator ||
      !a_isAnalog) {

        if(a_isAnalog) {
            // ..... analog subcircuit ...................................
            (*tstream) << "\n.Def:" << Type << " " << SubcircuitPortNames.join(" ");
            for (auto* pi : a_SymbolPaints)
              if(pi->Name == ".ID ") {
                ID_Text *pid = (ID_Text*)pi;
                for (const auto& sub_param : pid->subParameters) {
                  s = sub_param->name; // keep 'Name' unchanged
                  (*tstream) << " " << s.replace("=", "=\"") << '"';
                }
                break;
              }
            (*tstream) << '\n';

            // write all components with node names into netlist file
            for (auto* pc : a_DocComps)
              (*tstream) << pc->getNetlist();

            (*tstream) << ".Def:End\n";

          }
          else {
            if (a_isVerilog) {
              // ..... digital subcircuit ...................................
              (*tstream) << "\nmodule Sub_" << Type << " ("
                      << SubcircuitPortNames.join(", ") << ");\n";

              // subcircuit in/out connections
              if(!InPorts.isEmpty())
                (*tstream) << " input " << InPorts.join(", ") << ";\n";
              if(!OutPorts.isEmpty())
                (*tstream) << " output " << OutPorts.join(", ") << ";\n";
              if(!InOutPorts.isEmpty())
                (*tstream) << " inout " << InOutPorts.join(", ") << ";\n";

              // subcircuit connections
              if(!a_Signals.isEmpty()) {
                QList<DigSignal> values = a_Signals.values();
                QList<DigSignal>::const_iterator it;
                for (it = values.constBegin(); it != values.constEnd(); ++it) {
                  (*tstream) << " wire " << (*it).Name << ";\n";
                }
              }
              (*tstream) << "\n";

              // subcircuit parameters
              for (auto* pi : a_SymbolPaints)
                if(pi->Name == ".ID ") {
                  ID_Text *pid = (ID_Text*)pi;
                  for (const auto& sub_param : pid->subParameters) {
                    s = sub_param->name.section('=', 0,0);
                    QString v = misc::Verilog_Param(sub_param->name.section('=', 1,1));
                    (*tstream) << " parameter " << s << " = " << v << ";\n";
                  }
                  (*tstream) << "\n";
                  break;
                }

              // write all equations into netlist file
              for (auto* pc : a_DocComps) {
                if(pc->Model == "Eqn") {
                  (*tstream) << pc->get_Verilog_Code(NumPorts);
                }
              }

              if(a_Signals.find("gnd") != a_Signals.end())
              (*tstream) << " assign gnd = 0;\n"; // should appear only once

              // write all components into netlist file
              for (auto* pc : a_DocComps) {
                if(pc->Model != "Eqn") {
                  s = pc->get_Verilog_Code(NumPorts);
                  if(s.length()>0 && s.at(0) == '\xA7') {  //section symbol
                    ErrText->insertPlainText(s.mid(1));
                  }
                  else (*tstream) << s;
                }
              }

              (*tstream) << "endmodule\n";
            } else {
              // ..... digital subcircuit ...................................
              (*tstream) << VHDL_LIBRARIES;
              (*tstream) << "entity Sub_" << Type << " is\n";

              QString generic_str;
              for (auto* pi : a_SymbolPaints) {
                if(pi->Name == ".ID ") {
                  ID_Text *pid = (ID_Text*)pi;



                  for (const auto& sub_param : pid->subParameters) {
                    s = sub_param->name;
                    QString t = sub_param->type.isEmpty() ? "real" : sub_param->type;
                    generic_str += s.replace("=", " : "+t+" := ") + ";\n ";
                  }


                  break;
                }
              }
              if (!generic_str.isEmpty()) {
                (*tstream) << " generic (";
                (*tstream) << generic_str;
                (*tstream) << ");\n";
              }

              (*tstream) << " port ("
                        << SubcircuitPortNames.join(";\n ") << ");\n";


              (*tstream) << "end entity;\n"
                          << "use work.all;\n"
                          << "architecture Arch_Sub_" << Type << " of Sub_" << Type
                          << " is\n";

              if(!a_Signals.isEmpty()) {
                QList<DigSignal> values = a_Signals.values();
                QList<DigSignal>::const_iterator it;
                for (it = values.constBegin(); it != values.constEnd(); ++it) {
                  (*tstream) << " signal " << (*it).Name << " : "
                  << ((*it).Type.isEmpty() ?
                  VHDL_SIGNAL_TYPE : (*it).Type) << ";\n";
                }
              }

              // write all equations into netlist file
              for (auto* pc : a_DocComps) {
                if(pc->Model == "Eqn") {
                  ErrText->insertPlainText(
                              QObject::tr("WARNING: Equations in \"%1\" are 'time' typed.").
                  arg(pc->Name));
                  (*tstream) << pc->get_VHDL_Code(NumPorts);
                }
              }

              (*tstream) << "begin\n";

              if(a_Signals.find("gnd") != a_Signals.end())
              (*tstream) << " gnd <= '0';\n"; // should appear only once

              // write all components into netlist file
              for (auto* pc : a_DocComps) {
                if(pc->Model != "Eqn") {
                    s = pc->get_VHDL_Code(NumPorts);
                    if(s.length()>0 && s.at(0) == '\xA7') {  //section symbol
                      ErrText->insertPlainText(s.mid(1));
                  }
                  else (*tstream) << s;
                }
              }

              (*tstream) << "end architecture;\n";
            }
          }

    }


  // close file
  if(a_creatingLib) {
    ofile.close();
    delete tstream;
  }
}
// ---------------------------------------------------
// Write the netlist as subcircuit to the text stream 'stream'.
bool Schematic::createSubNetlist(QTextStream *stream, int& countInit,
                     QStringList& Collect, QPlainTextEdit *ErrText, int NumPorts)
{
//  int Collect_count = Collect.count();   // position for this subcircuit

  // TODO: NodeSets have to be put into the subcircuit block.
  if(!giveNodeNames(stream, countInit, Collect, ErrText, NumPorts)){
    fprintf(stderr, "Error giving NodeNames in createSubNetlist\n");
    return false;
  }

/*  Example for TODO
      for(it = Collect.at(Collect_count); it != Collect.end(); )
      if((*it).left(4) == "use ") {  // output all subcircuit uses
        (*stream) << (*it);
        it = Collect.remove(it);
      }
      else it++;*/

  // Emit subcircuit components
   createSubNetlistPlain(stream, ErrText, NumPorts);
   if (QucsSettings.DefaultSimulator != spicecompat::simQucsator &&
       a_isAnalog) {
      AbstractSpiceKernel *kern = new AbstractSpiceKernel(this);
      QStringList err_lst;
      if (!kern->checkSchematic(err_lst)) {
          QString s = QStringLiteral("Subcircuit %1 contains SPICE-incompatible components.\n"
                              "Check these components: %2 \n")
                  .arg(this->a_DocName).arg(err_lst.join("; "));
          ErrText->insertPlainText(s);
          return false;
      }
      kern->createSubNetlist(*stream);

      delete kern;
  }


  a_Signals.clear();  // was filled in "giveNodeNames()"
  return true;
}

// ---------------------------------------------------
// Detect simulation domain (analog/digital) by looking at component types.
bool Schematic::isDigitalCircuit()
{
  for (Component *pc : a_DocComps) {
      if(pc->isActive == COMP_IS_OPEN) continue;
      if(pc->Model.at(0) == '.' && pc->Model == ".Digi") {
          return true;  // Verilog simulation detected
      }
  }
  return false;  // Verilog simulation not found
}

// ---------------------------------------------------
// Determines the node names and writes subcircuits into netlist file.
int Schematic::prepareNetlist(QTextStream& stream, QStringList& Collect,
                              QPlainTextEdit *ErrText)
{
  if(a_showBias > 0) a_showBias = -1;  // do not show DC bias anymore

  a_isVerilog = false;
  a_isAnalog = true;
  bool isTruthTable = false;
  int allTypes = 0, NumPorts = 0;

  // Detect simulation domain (analog/digital) by looking at component types.
  for (Component *pc : a_DocComps) {
    if(pc->isActive == COMP_IS_OPEN) continue;
    if(pc->Model.at(0) == '.') {
      if(pc->Model == ".Digi") {
        if(allTypes & isDigitalComponent) {
          ErrText->appendPlainText(
             QObject::tr("ERROR: Only one digital simulation allowed."));
          return -10;
        }
        if(pc->Props.front()->Value != "TimeList")
          isTruthTable = true;
        if(pc->Props.back()->Value != "VHDL")
          a_isVerilog = true;
        allTypes |= isDigitalComponent;
        a_isAnalog = false;
      }
      else allTypes |= isAnalogComponent;
      if((allTypes & isComponent) == isComponent) {
        ErrText->appendPlainText(
           QObject::tr("ERROR: Analog and digital simulations cannot be mixed."));
        return -10;
      }
    }
    else if(pc->Model == "DigiSource") NumPorts++;
  }

  if((allTypes & isAnalogComponent) == 0) {
    if(allTypes == 0) {
      // If no simulation exists, assume analog simulation. There may
      // be a simulation within a SPICE file. Otherwise Qucsator will
      // output an error.
      a_isAnalog = true;
      allTypes |= isAnalogComponent;
      NumPorts = -1;
    }
    else {
      if(NumPorts < 1 && isTruthTable) {
        ErrText->appendPlainText(
           QObject::tr("ERROR: Digital simulation needs at least one digital source."));
        return -10;
      }
      if(!isTruthTable) NumPorts = 0;
    }
  }
  else {
    NumPorts = -1;
    a_isAnalog = true;
  }

  // first line is documentation
  bool has_header = true;
  if(allTypes & isAnalogComponent) {
    if (QucsSettings.DefaultSimulator != spicecompat::simQucsator) {
      has_header = false;
    } else {
      stream << '#';
    }
  } else if (a_isVerilog) {
    stream << "//";
  } else {
    stream << "--";
  }
  if (has_header) {
    stream << " Qucs " << PACKAGE_VERSION << "  " << a_DocName << "\n";
  }

  // set timescale property for verilog schematics
  if (a_isVerilog) {
    stream << "\n`timescale 1ps/100fs\n";
  }

  int countInit = 0;  // counts the nodesets to give them unique names

  if(!giveNodeNames(&stream, countInit, Collect, ErrText, NumPorts)){
    fprintf(stderr, "Error giving NodeNames\n");
    return -10;
  }

  if(allTypes & isAnalogComponent){
    return NumPorts;
  }

  if (!a_isVerilog) {
    stream << VHDL_LIBRARIES;
    stream << "entity TestBench is\n"
      << "end entity;\n"
      << "use work.all;\n";
  }
  return NumPorts;
}

// ---------------------------------------------------
// Write the beginning of digital netlist to the text stream 'stream'.
void Schematic::beginNetlistDigital(QTextStream& stream)
{
  if (a_isVerilog) {
    stream << "module TestBench ();\n";
    QList<DigSignal> values = a_Signals.values();
    QList<DigSignal>::const_iterator it;
    for (it = values.constBegin(); it != values.constEnd(); ++it) {
      stream << "  wire " << (*it).Name << ";\n";
    }
    stream << "\n";
  } else {
    stream << "architecture Arch_TestBench of TestBench is\n";
    QList<DigSignal> values = a_Signals.values();
    QList<DigSignal>::const_iterator it;
    for (it = values.constBegin(); it != values.constEnd(); ++it) {
      stream << "  signal " << (*it).Name << " : "
        << ((*it).Type.isEmpty() ?
        VHDL_SIGNAL_TYPE : (*it).Type) << ";\n";
    }
    stream << "begin\n";
  }

  if(a_Signals.find("gnd") != a_Signals.end()) {
    if (a_isVerilog) {
      stream << "  assign gnd = 0;\n";
    } else {
      stream << "  gnd <= '0';\n";  // should appear only once
    }
  }
}

// ---------------------------------------------------
// Write the end of digital netlist to the text stream 'stream'.
void Schematic::endNetlistDigital(QTextStream& stream)
{
  if (a_isVerilog) {
  } else {
    stream << "end architecture;\n";
  }
}

// ---------------------------------------------------
// write all components with node names into the netlist file
QString Schematic::createNetlist(QTextStream& stream, int NumPorts)
{
  if(!a_isAnalog) {
    beginNetlistDigital(stream);
  }

  a_Signals.clear();  // was filled in "giveNodeNames()"
  FileList.clear();

  QString s, Time;
  for(Component *pc : a_DocComps) {
    if(pc->Model == "CMD") continue; // Skip "system command" component. It must not go to the simulation backend
    if(a_isAnalog) {
      s = pc->getNetlist();
    }
    else {
      if(pc->Model == ".Digi" && pc->isActive) {  // simulation component ?
        if(NumPorts > 0) { // truth table simulation ?
          if (a_isVerilog)
            Time = QString::number((1 << NumPorts));
          else
            Time = QString::number((1 << NumPorts) - 1) + " ns";
        } else {
          Time = pc->Props.at(1)->Value;
        if (a_isVerilog) {
          if(!misc::Verilog_Time(Time, pc->Name)) return Time;
        } else {
          if(!misc::VHDL_Time(Time, pc->Name)) return Time;  // wrong time format
        }
        }
      }
      if (a_isVerilog) {
        s = pc->get_Verilog_Code(NumPorts);
      } else {
        s = pc->get_VHDL_Code(NumPorts);
      }
      if (s.length()>0 && s.at(0) == '\xA7'){
          return s; // return error
      }
    }
    stream << s;
  }

  if(!a_isAnalog) {
    endNetlistDigital(stream);
  }

  return Time;
}


void Schematic::clearSignalsAndFileList()
{
    a_Signals.clear();  // was filled in "giveNodeNames()"
    FileList.clear();
}

void Schematic::clearSignals()
{
    a_Signals.clear();
}
// vim:ts=8:sw=2:noet

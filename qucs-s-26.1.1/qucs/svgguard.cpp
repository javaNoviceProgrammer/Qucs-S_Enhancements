/***************************************************************************
                               svgguard.cpp
                              --------------
 ***************************************************************************/

#include "svgguard.h"

#include "zipfile.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QIODevice>
#include <QHash>
#include <QLocale>
#include <QXmlStreamReader>

#include <algorithm>
#include <vector>

namespace qucs_s::svg {
namespace {

// The most an .svgz is inflated to be looked at (the archives elsewhere
// allow 128 MB a file).
constexpr qsizetype kMaxInflated = 64 << 20;

// A container drawn only where something refers to what is in it: its
// elements cost nothing until a <use> names them.
bool referredOnly(QStringView name)
{
    return name == u"defs" || name == u"symbol" || name == u"marker" || name == u"clipPath" || name == u"mask"
           || name == u"pattern" || name == u"linearGradient" || name == u"radialGradient";
}

// gzip (what an .svgz holds): its header taken off, the rest inflated.
QByteArray unzipped(const QByteArray& bytes)
{
    if (bytes.size() < 18 || uchar(bytes.at(0)) != 0x1F || uchar(bytes.at(1)) != 0x8B || uchar(bytes.at(2)) != 8) return {};
    const int flags = uchar(bytes.at(3));
    qsizetype at = 10;
    if ((flags & 0x04) != 0) {   // fields of its own
        if (at + 2 > bytes.size()) return {};
        at += 2 + (uchar(bytes.at(at)) | (uchar(bytes.at(at + 1)) << 8));
    }
    for (const int flag : {0x08, 0x10}) {   // the file's name, a comment
        if ((flags & flag) == 0) continue;
        while (at < bytes.size() && bytes.at(at) != '\0') ++at;
        ++at;
    }
    if ((flags & 0x02) != 0) at += 2;   // a sum over the header
    if (at <= 0 || at >= bytes.size()) return {};
    bool ok = false;
    const QByteArray out = zip::inflate(bytes.mid(at), &ok, kMaxInflated);
    return ok ? out : QByteArray();
}

// What the elements belonging to one id hold (index 0: the document
// itself). An element with an id of its own, and one of the containers
// above, begin another.
struct Scope {
    qint64 own = 0;             ///< the elements counted here
    std::vector<int> inside;    ///< the scopes drawn where they stand in this one
    QStringList refers;         ///< what the <use> elements of this one name
};

qint64 plus(qint64 a, qint64 b)
{
    return a > kMaxNodes - b ? kMaxNodes : a + b;
}

} // namespace

qint64 nodes(const QByteArray& raw)
{
    QByteArray bytes = raw;
    if (bytes.size() > 2 && uchar(bytes.at(0)) == 0x1F && uchar(bytes.at(1)) == 0x8B) bytes = unzipped(bytes);
    // One that names nothing again: its work is its size, which QtSvg
    // reads in step with it. (A prefixed name is a reference too, and
    // QtSvg honours it: <svg:use> expands as <use> does. Nothing else is
    // asked of the bytes - a root <svg> may stand after any amount of
    // comment, and what is no XML at all parses to nothing here.)
    if (bytes.isEmpty() || (!bytes.contains("<use") && !bytes.contains(":use"))) return 0;

    std::vector<Scope> scopes(1);
    QHash<QString, std::vector<int>> byId;   // (each definition of an id: a file may hold several)
    std::vector<int> enclosing{0};
    std::vector<char> began;   // whether that open element began a scope
    qint64 elements = 0, uses = 0;
    // Read as QtSvg reads it, its namespaces not processed: processed, a
    // prefix nothing declares (a damaged attribute's name) ended the reading
    // here - 15 levels of 30 counted - where QtSvg read on and expanded the
    // rest. A name's prefix is dropped (<svg:use>, xlink:href, whatever
    // their URIs).
    QXmlStreamReader xml(bytes);
    xml.setNamespaceProcessing(false);
    const auto local = [](QStringView qualified) {
        const qsizetype colon = qualified.lastIndexOf(QLatin1Char(':'));
        return colon < 0 ? qualified : qualified.sliced(colon + 1);
    };
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isEndElement()) {
            if (!began.empty()) {
                if (began.back() != 0 && enclosing.size() > 1) enclosing.pop_back();
                began.pop_back();
            }
            continue;
        }
        if (!xml.isStartElement()) continue;
        const QStringView name = local(xml.qualifiedName());
        const QXmlStreamAttributes attrs = xml.attributes();
        // Every attribute named id, whatever its prefix, names the element:
        // QtSvg takes id, else xml:id, and a decoy a:id='z' written before
        // the real one was all the guard saw. More names than QtSvg reads
        // cost only a hostile file its refusal.
        QStringList ids;
        for (const QXmlStreamAttribute& a : attrs)
            if (local(a.qualifiedName()) == u"id" && !a.value().isEmpty()) ids << a.value().toString();
        ids.removeDuplicates();   // (id and xml:id alike: one definition)
        const bool apart = referredOnly(name);
        int scope = enclosing.back();
        if (!ids.isEmpty() || apart) {
            scopes.push_back({});
            const int made = int(scopes.size()) - 1;
            if (!apart) scopes[scope].inside.push_back(made);
            for (const QString& id : ids) byId[id].push_back(made);
            scope = made;
            enclosing.push_back(made);
            began.push_back(1);
        } else {
            began.push_back(0);
        }
        scopes[scope].own += 1;
        if (name == u"use") {
            ++uses;
            // Every href whatever its prefix's URI is a reference: xlink:href
            // bound to another URI than xlink's (a byte of it damaged) was
            // read as none, and its file of 30 nested <use> expanded by QtSvg
            // past a billion elements; and a decoy href='#none' written before
            // the one QtSvg follows was all the guard followed.
            // (One name in both href and xlink:href, as SVG 2 writers give
            // it for older readers, is one reference.)
            QStringList named;
            for (const QXmlStreamAttribute& a : attrs) {
                if (local(a.qualifiedName()) != u"href") continue;
                const QStringView href = a.value().trimmed();
                if (href.startsWith(QLatin1Char('#'))) named << href.mid(1).toString();
            }
            named.removeDuplicates();
            scopes[scope].refers << named;
        }
        // A file that holds this many elements itself draws no faster than
        // one that asks for them through its references.
        if (++elements >= kMaxNodes) return kMaxNodes;
    }

    // What each scope draws: the scopes in it, and every definition each of
    // its references may mean. An id defined twice - a stretch of the file
    // repeated, its first copy of "b16" near empty - was taken at its first
    // alone, counted a few, where QtSvg took a full one and did not finish.
    std::vector<std::vector<int>> kids(scopes.size());
    for (std::size_t s = 0; s < scopes.size(); ++s) {
        kids[s] = scopes[s].inside;
        for (const QString& ref : scopes[s].refers)
            if (const auto it = byId.constFind(ref); it != byId.constEnd()) kids[s].insert(kids[s].end(), it->begin(), it->end());
    }
    const auto childOf = [&kids](int s, std::size_t k) { return kids[std::size_t(s)][k]; };
    struct Frame {
        int scope;
        qint64 sum;
        std::size_t next;
    };
    std::vector<qint64> cost(scopes.size(), 0);
    bool cyclic = false;   // a reference back into what is being counted
    std::vector<char> state(scopes.size(), 0);   // 0 untouched, 1 under way, 2 counted
    const auto countFrom = [&](int root) {
        std::vector<Frame> stack{{root, scopes[std::size_t(root)].own, 0}};
        state[std::size_t(root)] = 1;
        while (!stack.empty()) {
            Frame& f = stack.back();
            if (f.sum >= kMaxNodes || f.next >= kids[std::size_t(f.scope)].size()) {
                const qint64 value = f.sum;
                cost[std::size_t(f.scope)] = value;
                state[std::size_t(f.scope)] = 2;
                stack.pop_back();
                if (stack.empty()) return value;
                stack.back().sum = plus(stack.back().sum, value);
                continue;
            }
            const int kid = childOf(f.scope, f.next++);
            if (kid < 0) continue;                                      // a name nothing defines
            if (state[std::size_t(kid)] == 2) {                         // counted before
                f.sum = plus(f.sum, cost[std::size_t(kid)]);
                continue;
            }
            if (state[std::size_t(kid)] == 1) {                         // round to itself
                cyclic = true;
                continue;
            }
            state[std::size_t(kid)] = 1;
            stack.push_back({kid, scopes[std::size_t(kid)].own, 0});
        }
        return qint64(0);
    };
    qint64 answer = countFrom(0);
    // And every scope nothing at the root draws: QtSvg resolves each <use>
    // as it reads it, drawn or not - a bomb in <defs> that nothing used
    // counted 0 here and hung the reader.
    // The most any of them asks for.
    for (int s = 1; s < int(scopes.size()) && answer < kMaxNodes; ++s)
        if (state[std::size_t(s)] == 0 && !scopes[std::size_t(s)].refers.isEmpty()) answer = std::max(answer, countFrom(s));
    // References that come round to what refers to them, and many of them:
    // what is counted past such a reference is counted short, and QtSvg
    // walks it at length. A group's start tag doubled, unclosed, put the
    // 17 levels after it inside it, each referring back to it: counted a
    // few thousand, QtSvg did not finish. (One that refers to itself alone,
    // or a few, is read: a broken file, drawn as QtSvg draws it.)
    if (cyclic && uses >= 16) return kMaxNodes;
    return answer;
}

bool expandsTooFar(const QByteArray& bytes, qint64* found)
{
    const qint64 count = nodes(bytes);
    if (found != nullptr) *found = count;
    return count >= kMaxNodes;
}

bool fileExpandsTooFar(const QString& path, qint64* found, QByteArray* hash)
{
    if (hash != nullptr) hash->clear();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (found != nullptr) *found = 0;
        return false;
    }
    return deviceExpandsTooFar(f, found, hash);
}

bool deviceExpandsTooFar(QIODevice& device, qint64* found, QByteArray* hash)
{
    if (hash != nullptr) hash->clear();
    const QByteArray bytes = device.read(kMaxInflated);
    if (hash != nullptr) {
        // The bytes counted, not the file read again after: one written
        // again in between is told apart by what reads it next. A read
        // that fails leaves none (its reader then trusts no later read).
        QCryptographicHash sha(QCryptographicHash::Sha1);
        sha.addData(bytes);
        if (sha.addData(&device)) *hash = sha.result();
    }
    return expandsTooFar(bytes, found);
}

qint64 fileSvgSize(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return 0;
    const QByteArray head = f.peek(2);
    if (head.size() < 2 || uchar(head.at(0)) != 0x1F || uchar(head.at(1)) != 0x8B) return f.size();
    const QByteArray svg = unzipped(f.read(kMaxInflated));
    return svg.isEmpty() ? qint64(kMaxInflated) : qint64(svg.size());
}

QString tooFarSaid(qint64 found)
{
    Q_UNUSED(found);
    return QCoreApplication::translate("svg", "it asks for more than %1 nodes through its <use> references")
        .arg(QLocale().toString(kMaxNodes));
}

} // namespace qucs_s::svg

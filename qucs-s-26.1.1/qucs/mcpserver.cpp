/*
 * mcpserver.cpp - the host's tools as an MCP server
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "mcpserver.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace qucs_s::mcp {

namespace {

// (The request's id as it came - null too, which was answered as 0.)
QJsonObject response(const QJsonValue& id, const QJsonObject& result)
{
    return {{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), id.isUndefined() ? QJsonValue(QJsonValue::Null) : id},
            {QStringLiteral("result"), result}};
}

QJsonObject failure(const QJsonValue& id, int code, const QString& text)
{
    return {{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), id.isUndefined() ? QJsonValue(QJsonValue::Null) : id},
            {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code}, {QStringLiteral("message"), text}}}};
}

// The protocol's version the server answers with: the client's, if it is
// one the server knows; else the latest it knows (MCP: "another protocol
// version it supports"). (Any was given back - "1999-01-01" too, a text
// of a version none has.)
QString protocolVersionFor(const QJsonValue& asked)
{
    static const QStringList known{QStringLiteral("2024-11-05"), QStringLiteral("2025-03-26"), QStringLiteral("2025-06-18"),
                                   QStringLiteral("2025-11-25")};
    const QString version = asked.toString();
    return known.contains(version) ? version : known.last();
}

QString idKey(const QJsonValue& id)
{
    return id.isString() ? id.toString() : QString::number(id.toDouble(), 'g', 17);
}

// ---- max_chars: an answer no longer than the caller wants.

QByteArray compact(const QJsonValue& v)
{
    if (v.isObject()) return QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact);
    if (v.isArray()) return QJsonDocument(v.toArray()).toJson(QJsonDocument::Compact);
    return QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact).mid(1).chopped(1);
}

// A list already cut ends in "… n more"; an object has "…": "n more"; a
// text ends in "… (n more characters)".
const QString kMoreKey = QStringLiteral("…");
const QRegularExpression& moreItems()
{
    static const QRegularExpression re(QStringLiteral("^… (\\d+) more$"));
    return re;
}
const QRegularExpression& moreText()
{
    static const QRegularExpression re(QStringLiteral("^(.*)… \\((\\d+) more characters\\)$"), QRegularExpression::DotMatchesEverythingOption);
    return re;
}
int moreOf(const QJsonArray& a)
{
    const QRegularExpressionMatch m = a.isEmpty() || !a.last().isString() ? QRegularExpressionMatch() : moreItems().match(a.last().toString());
    return m.hasMatch() ? m.captured(1).toInt() : -1;
}
int moreOf(const QJsonObject& o)
{
    const QString more = o.value(kMoreKey).toString();
    return more.endsWith(QLatin1String(" more")) ? more.section(QLatin1Char(' '), 0, 0).toInt() : -1;
}

// Where in an answer the most is to cut - its path of keys and indices.
// First (\a pass 0) a list of more than one item, an object of many keys
// (a map: a netlist's nodes, an operating point's) below the top, a text
// of more than 80 characters; then, when those are cut as far as they go,
// any list or object below the top that is not tiny, a text of more than
// 60: a single item, a record's fields; last (2), a list or object of one
// whose item could be cut: a nest too deep for max_chars, cut where it
// must be. (It was not: the answer was cut at its end as text, no JSON.)
struct Spot {
    QList<QJsonValue> path;
    qsizetype size = 0;
};
// Whether \a v can be cut itself: a list, an object, a long text. (A
// list of one such item has it cut first, not the list emptied.)
bool cuttable(const QJsonValue& v)
{
    return v.isArray() || v.isObject() || (v.isString() && v.toString().size() > 60);
}

// (\a all, given, gets every spot that could be cut, in the order walked.)
void biggest(const QJsonValue& v, QList<QJsonValue>& path, Spot& best, int pass, QList<Spot>* all = nullptr)
{
    const bool last = pass > 0;
    if (v.isArray()) {
        const QJsonArray a = v.toArray();
        const qsizetype items = a.size() - (moreOf(a) >= 0 ? 1 : 0);
        if (items > 1 || (last && items == 1 && (pass == 2 || !cuttable(a.first())))) {
            if (const qsizetype size = compact(v).size(); size > 24) {
                if (size > best.size) best = Spot{path, size};
                if (all != nullptr) all->append(Spot{path, size});
            }
        }
        for (int i = 0; i < a.size(); ++i) {
            path.append(i);
            biggest(a.at(i), path, best, pass, all);
            path.removeLast();
        }
    } else if (v.isObject()) {
        const QJsonObject o = v.toObject();
        const qsizetype keys = o.size() - (moreOf(o) >= 0 ? 1 : 0);
        const auto only = [&o]() -> QJsonValue {
            for (auto it = o.begin(); it != o.end(); ++it)
                if (it.key() != kMoreKey) return it.value();
            return QJsonValue();
        };
        if (!path.isEmpty() && (keys >= (last ? 2 : 8) || (last && keys == 1 && (pass == 2 || !cuttable(only()))))) {
            if (const qsizetype size = compact(v).size(); size > 24) {
                if (size > best.size) best = Spot{path, size};
                if (all != nullptr) all->append(Spot{path, size});
            }
        }
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (it.key() == kMoreKey) continue;
            path.append(it.key());
            biggest(it.value(), path, best, pass, all);
            path.removeLast();
        }
    } else if (v.isString() && v.toString().size() > (last ? 60 : 80)) {
        if (v.toString().size() > best.size) best = Spot{path, v.toString().size()};
        if (all != nullptr) all->append(Spot{path, v.toString().size()});
    }
}

// \a v with the list, object or text at \a path halved (a list of one, an
// object of one field, to none).
QJsonValue halvedAt(const QJsonValue& v, const QList<QJsonValue>& path, int depth = 0)
{
    if (depth == path.size()) {
        if (v.isArray()) {
            QJsonArray a = v.toArray();
            int more = moreOf(a);
            if (more >= 0) a.removeLast();
            else more = 0;
            const qsizetype keep = a.size() / 2;
            more += int(a.size() - keep);
            while (a.size() > keep) a.removeLast();
            a.append(QStringLiteral("… %1 more").arg(more));
            return a;
        }
        if (v.isObject()) {
            QJsonObject o = v.toObject();
            int more = std::max(0, moreOf(o));
            o.remove(kMoreKey);
            const QStringList keys = o.keys();
            const qsizetype keep = keys.size() / 2;
            for (qsizetype i = keep; i < keys.size(); ++i) o.remove(keys.at(i));
            more += int(keys.size() - keep);
            o.insert(kMoreKey, QStringLiteral("%1 more").arg(more));
            return o;
        }
        QString s = v.toString();
        int more = 0;
        if (const QRegularExpressionMatch m = moreText().match(s); m.hasMatch()) {
            s = m.captured(1);
            more = m.captured(2).toInt();
        }
        const qsizetype keep = s.size() / 2;
        return s.left(keep) + QStringLiteral("… (%1 more characters)").arg(more + s.size() - keep);
    }
    const QJsonValue key = path.at(depth);
    if (v.isObject()) {
        QJsonObject o = v.toObject();
        o.insert(key.toString(), halvedAt(o.value(key.toString()), path, depth + 1));
        return o;
    }
    QJsonArray a = v.toArray();
    a.replace(key.toInt(), halvedAt(a.at(key.toInt()), path, depth + 1));
    return a;
}

// Its length in characters, as max_chars counts (compact() is UTF-8).
qsizetype chars(const QJsonValue& v)
{
    return QString::fromUtf8(compact(v)).size();
}

// \a v with \a need characters or a little more cut from its end - a
// list's last items, an object's last fields, a text's end - and no more:
// an item too big to leave out whole is cut itself, and left out only if
// that is not enough.
QJsonValue shed(const QJsonValue& v, qsizetype need)
{
    if (v.isString()) {
        QString s = v.toString();
        int more = 0;
        if (const QRegularExpressionMatch m = moreText().match(s); m.hasMatch()) {
            s = m.captured(1);
            more = m.captured(2).toInt();
        }
        const qsizetype keep = std::max<qsizetype>(0, s.size() - need - 28);
        return s.left(keep) + QStringLiteral("… (%1 more characters)").arg(more + s.size() - keep);
    }
    // The item at the end, \a size with its comma: cut, if it can be and
    // leaving it out would take more than is needed - again, if a little
    // short (a first item has no comma; left out whole for a character, a
    // big item took all but the answer's first line with it) - then left
    // out, if that was not enough: true. What is removed is net of the
    // count of what is left out, \a count characters, written once (a
    // number left out may be shorter than its "… 1 more"), and counted in
    // characters, as max_chars counts them ("…" is three bytes).
    qsizetype removed = 0;
    int left = 0;
    const auto take = [&removed, &left, need](QJsonValue& item, qsizetype size, qsizetype extra, qsizetype count) -> bool {
        if (size > need - removed && cuttable(item)) {
            for (int again = 0; again < 3 && removed < need; ++again) {
                const QJsonValue cut = shed(item, need - removed);
                const qsizetype now = chars(cut) + extra;
                if (now >= size) break;
                removed += size - now;
                size = now;
                item = cut;
            }
            if (removed >= need) return false;   // (kept, cut)
        }
        removed += size - (left++ == 0 ? count : 0);
        return true;
    };
    if (v.isArray()) {
        QJsonArray a = v.toArray();
        int more = moreOf(a);
        if (more >= 0) a.removeLast();
        const qsizetype count = more >= 0 ? 0 : QString::fromUtf8(compact(QStringLiteral("… %1 more").arg(1))).size() + 1;
        more = std::max(0, more);
        while (!a.isEmpty() && removed < need) {
            QJsonValue item = a.last();
            if (!take(item, chars(item) + 1, 1, count)) {
                a.replace(a.size() - 1, item);
                break;
            }
            a.removeLast();
            ++more;
        }
        if (more > 0) a.append(QStringLiteral("… %1 more").arg(more));
        return a;
    }
    QJsonObject o = v.toObject();
    int more = moreOf(o);
    o.remove(kMoreKey);
    const qsizetype count = more >= 0 ? 0 : kMoreKey.size() + QString::fromUtf8(compact(QStringLiteral("%1 more").arg(1))).size() + 4;
    more = std::max(0, more);
    QStringList keys = o.keys();
    while (!keys.isEmpty() && removed < need) {
        const qsizetype extra = keys.last().size() + 4;   // ("key":,)
        QJsonValue item = o.value(keys.last());
        if (!take(item, chars(item) + extra, extra, count)) {
            o.insert(keys.last(), item);
            break;
        }
        o.remove(keys.takeLast());
        ++more;
    }
    if (more > 0) o.insert(kMoreKey, QStringLiteral("%1 more").arg(more));
    return o;
}

QJsonValue shedAt(const QJsonValue& v, const QList<QJsonValue>& path, qsizetype need, int depth = 0)
{
    if (depth == path.size()) return shed(v, need);
    const QJsonValue key = path.at(depth);
    if (v.isObject()) {
        QJsonObject o = v.toObject();
        o.insert(key.toString(), shedAt(o.value(key.toString()), path, need, depth + 1));
        return o;
    }
    QJsonArray a = v.toArray();
    a.replace(key.toInt(), shedAt(a.at(key.toInt()), path, need, depth + 1));
    return a;
}

// \a v with the spots at \a paths halved, none of them in another, in one
// rebuild (halvedAt() for each copied a list as long as its siblings at
// each of them).
QJsonValue halvedAll(const QJsonValue& v, const QList<const QList<QJsonValue>*>& paths, int depth = 0)
{
    for (const QList<QJsonValue>* p : paths)
        if (p->size() == depth) return halvedAt(v, *p, depth);
    if (v.isObject()) {
        QHash<QString, QList<const QList<QJsonValue>*>> under;
        for (const QList<QJsonValue>* p : paths) under[p->at(depth).toString()] << p;
        QJsonObject o = v.toObject();
        for (auto it = under.cbegin(); it != under.cend(); ++it) o.insert(it.key(), halvedAll(o.value(it.key()), it.value(), depth + 1));
        return o;
    }
    if (v.isArray()) {
        QHash<int, QList<const QList<QJsonValue>*>> under;
        for (const QList<QJsonValue>* p : paths) under[p->at(depth).toInt()] << p;
        QJsonArray a = v.toArray();
        for (auto it = under.cbegin(); it != under.cend(); ++it) a.replace(it.key(), halvedAll(a.at(it.key()), it.value(), depth + 1));
        return a;
    }
    return v;
}

// \a text cut to \a most characters. JSON stays JSON: its biggest lists,
// maps and texts halved, the biggest first, until the biggest alone is
// more than is too much, then that cut by just so much - then single
// items and a record's fields, then the top's own fields left out, the
// biggest first - with 'trimmed' saying what was cut, as long as there is
// room for. (Cut at the end as text, JSON did not parse after it.) A text
// is cut at its end.
QString trimmedText(const QString& text, int most)
{
    if (text.size() <= most) return text;
    const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8());
    if (doc.isObject() || doc.isArray()) {
        QJsonValue value = doc.isObject() ? QJsonValue(doc.object()) : QJsonValue(doc.array());
        QStringList cut, leftOut;
        // 'trimmed', as long as it fits: what was cut, or less.
        const auto note = [&](int level) {
            QString note;
            if (level == 0)
                note = QStringLiteral("to %1 characters or less of %2, as max_chars asks: %3 cut%4 - the tool's own filters ask for less, "
                                      "a larger max_chars for more")
                           .arg(most)
                           .arg(text.size())
                           .arg(cut.isEmpty() ? QStringLiteral("nothing") : cut.mid(0, 6).join(QStringLiteral(", ")),
                                leftOut.isEmpty() ? QString() : QStringLiteral("; left out: %1").arg(leftOut.mid(0, 8).join(QStringLiteral(", "))));
            else if (level == 1)
                note = QStringLiteral("cut to %1 of %2 characters (max_chars)%3")
                           .arg(most)
                           .arg(text.size())
                           .arg(leftOut.isEmpty() ? QString() : QStringLiteral("; left out: %1").arg(leftOut.mid(0, 4).join(QStringLiteral(", "))));
            else
                note = QStringLiteral("cut (max_chars)");
            return note;
        };
        const auto noted = [&](const QJsonValue& v, int level) {
            if (!v.isObject()) return QString::fromUtf8(compact(v));
            QJsonObject o = v.toObject();
            o.insert(QStringLiteral("trimmed"), note(level));
            return QString::fromUtf8(compact(o));
        };
        const auto fits = [&](const QJsonValue& v) { return noted(v, 2).size() <= most; };
        // Its size with room for the note that says the most, where that
        // takes no more than a fifth of max_chars - while what is cut is
        // the answer's lists, maps and texts, not its last item. (Cut to the
        // shortest note, the answer said only "cut (max_chars)" - not what.)
        const auto measured = [&](const QJsonValue& v, bool roomy) {
            const qsizetype bare = noted(v, 2).size();
            if (!v.isObject() || !roomy) return bare;
            for (int level = 0; level < 2; ++level)
                if (const qsizetype more = note(level).size() - note(2).size() + 8 + (cut.size() < 6 ? 64 : 0); more <= most / 5) return bare + more;
            return bare;
        };
        // More than twice too long: every spot at least half as big as the
        // biggest halved in the same round - not one a round, each round
        // all of it written out again: 300 fields of lists of records took
        // 8 s, the window waiting. Then one a round, the biggest, to fit.
        const auto step = [](const QJsonValue& k) { return (k.isString() ? k.toString() : QString::number(k.toInt())) + QChar(k.isString() ? 1 : 2); };
        const auto rounds = [&](int pass) {
            for (int round = 0; round < 2000; ++round) {
                const qsizetype now = measured(value, pass < 2);
                if (now <= most) return;
                QList<QJsonValue> path;
                Spot best;
                QList<Spot> all;
                biggest(value, path, best, pass, now > 2 * qsizetype(most) ? &all : nullptr);
                if (best.size == 0) return;
                QList<Spot> chosen{best};
                if (!all.isEmpty()) {
                    // (The biggest first: a spot's parts are smaller than it,
                    // and come after it - left, as it is halved.)
                    std::stable_sort(all.begin(), all.end(), [](const Spot& a, const Spot& b) { return a.size > b.size; });
                    chosen.clear();
                    QSet<QString> taken;
                    for (const Spot& s : std::as_const(all)) {
                        if (2 * s.size < best.size) break;
                        // (Inside one taken: a path of it is.)
                        QString key;
                        bool inside = taken.contains(key);
                        for (const QJsonValue& k : s.path) {
                            if (inside) break;
                            key += step(k);
                            inside = taken.contains(key);
                        }
                        if (inside) continue;
                        taken.insert(key);
                        chosen << s;
                    }
                }
                QJsonValue next;
                if (chosen.size() > 1) {
                    QList<const QList<QJsonValue>*> paths;
                    for (const Spot& s : std::as_const(chosen)) paths << &s.path;
                    next = halvedAll(value, paths);
                    // (Halved past max_chars: the biggest alone, as far as
                    // it must be.)
                    if (measured(next, pass < 2) < most) {
                        chosen = {best};
                        next = QJsonValue(QJsonValue::Undefined);
                    }
                }
                if (chosen.size() == 1) {
                    // Cut by as much as is too much, but by no more than
                    // half of it - a list of records keeps a few, each cut
                    // inside - the next round going on. (Halved by its count
                    // of items, a list of seven big items kept three: the
                    // answer came back at 0.43 of max_chars; and [a nest, 7]
                    // kept the nest and grew, "… 1 more" for the 7.)
                    next = shedAt(value, best.path, std::min(now - most, best.size / 2));
                }
                value = next;
                for (const Spot& s : std::as_const(chosen)) {
                    QStringList where;
                    for (const QJsonValue& k : s.path) where << (k.isString() ? k.toString() : QStringLiteral("[]"));
                    const QString at = where.isEmpty() ? QStringLiteral("the list") : where.join(QLatin1Char('.')).replace(QStringLiteral(".[]"), QStringLiteral("[]"));
                    if (!cut.contains(at)) cut << at;
                }
            }
        };
        rounds(0);
        rounds(1);
        rounds(2);
        // Still too long: the top's own fields, the biggest first, left out.
        if (value.isObject()) {
            QJsonObject o = value.toObject();
            while (!fits(o) && !o.isEmpty()) {
                QString key;
                qsizetype size = -1;
                for (auto it = o.begin(); it != o.end(); ++it)
                    if (const qsizetype s = compact(it.value()).size() + it.key().size(); s > size) {
                        size = s;
                        key = it.key();
                    }
                o.remove(key);
                leftOut << key;
            }
            value = o;
        }
        for (int level = 0; level <= 2; ++level)
            if (const QString out = noted(value, level); out.size() <= most) return out;
    }
    // A text, or JSON that would not fit even so: cut at its end.
    const qsizetype keep = std::max(0, most - 70);
    return text.left(keep) + QStringLiteral("\n… (%1 more characters: a larger max_chars gives them)").arg(text.size() - keep);
}

} // namespace

bool readMaxChars(const QJsonValue& v, int* most)
{
    double n = 0;
    if (v.isDouble()) {
        n = v.toDouble();
    } else if (v.isString()) {
        // Its digits, as a client with no type for it sends them.
        static const QRegularExpression digits(QStringLiteral("^\\s*(\\d{1,12})\\s*$"));
        const QRegularExpressionMatch m = digits.match(v.toString());
        if (!m.hasMatch()) return false;
        n = m.captured(1).toDouble();
    } else {
        return false;
    }
    if (n < 200 || n != std::floor(n)) return false;
    *most = int(std::min(n, 1e9));
    return true;
}

QString maxCharsRefusal(const QJsonValue& v)
{
    QString given;
    if (v.isDouble()) given = QStringLiteral("the number %1").arg(v.toDouble(), 0, 'g', 12);
    else if (v.isString()) given = QStringLiteral("the text \"%1\"").arg(v.toString().left(40));
    else if (v.isBool()) given = v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    else if (v.isArray()) given = QStringLiteral("a list");
    else if (v.isObject()) given = QStringLiteral("an object");
    else given = QStringLiteral("null");
    return QStringLiteral("max_chars is a whole number of characters, 200 or more (1000, or \"1000\"), not %1. Nothing was done.").arg(given);
}

QJsonObject trimmedTo(const QJsonObject& result, int most)
{
    QJsonArray content = result.value(QLatin1String("content")).toArray();
    QList<int> texts;
    qsizetype total = 0;
    const auto textAt = [&content](int i) { return content.at(i).toObject().value(QLatin1String("text")).toString(); };
    const auto setText = [&content](int i, const QString& text) {
        QJsonObject o = content.at(i).toObject();
        o.insert(QStringLiteral("text"), text);
        content.replace(i, o);
    };
    for (int i = 0; i < content.size(); ++i)
        if (content.at(i).toObject().value(QLatin1String("type")).toString() == QLatin1String("text")) {
            texts << i;
            total += textAt(i).size();
        }
    if (texts.isEmpty() || total <= most) return result;
    if (texts.size() == 1) {
        setText(texts.first(), trimmedText(textAt(texts.first()), most));
    } else {
        // Several texts - a batch's answers, each under its line: the
        // longest cut first, to what leaves the others room, none below 100.
        for (int round = 0; round < 3 * int(texts.size()) && total > most; ++round) {
            int longest = -1;
            qsizetype size = 0;
            for (int i : std::as_const(texts))
                if (const qsizetype s = textAt(i).size(); s > size) {
                    size = s;
                    longest = i;
                }
            const qsizetype target = std::max<qsizetype>(100, size - (total - most));
            if (longest < 0 || target >= size) break;
            const QString cut = trimmedText(textAt(longest), int(target));
            total += cut.size() - size;
            setText(longest, cut);
        }
    }
    QJsonObject r = result;
    r.insert(QStringLiteral("content"), content);
    return r;
}

namespace {
// A result's first text read as JSON (none: a null document).
QJsonDocument firstTextJson(const QJsonObject& result)
{
    for (const QJsonValue& v : result.value(QLatin1String("content")).toArray())
        if (v.toObject().value(QLatin1String("type")).toString() == QLatin1String("text"))
            return QJsonDocument::fromJson(v.toObject().value(QLatin1String("text")).toString().toUtf8());
    return {};
}

// structuredOf(), its first text read already: \a doc.
QJsonObject structuredOf(const QJsonObject& result, const QJsonDocument& doc)
{
    QStringList texts;
    for (const QJsonValue& v : result.value(QLatin1String("content")).toArray())
        if (v.toObject().value(QLatin1String("type")).toString() == QLatin1String("text"))
            texts << v.toObject().value(QLatin1String("text")).toString();
    QJsonObject structured;
    if (result.value(QLatin1String("isError")).toBool()) {
        // (An error told as JSON - a script's, with its line - as its fields.)
        if (doc.isObject() && doc.object().contains(QLatin1String("error"))) structured = doc.object();
        else structured.insert(QStringLiteral("error"), texts.isEmpty() ? QString() : texts.first());
    } else if (!texts.isEmpty()) {
        if (doc.isObject()) structured = doc.object();
        else if (doc.isArray()) structured.insert(QStringLiteral("items"), doc.array());
        else structured.insert(QStringLiteral("summary"), texts.first());
    }
    // What follows the first text: what changed since the conversation's
    // last call, and notes (a document switched from its symbol, ...).
    QJsonArray notes;
    for (int i = 1; i < texts.size(); ++i) {
        static const QString since = QStringLiteral("Since your last call: ");
        const QString t = texts.at(i).trimmed();
        if (t.startsWith(since)) structured.insert(QStringLiteral("since_last_call"), t.mid(since.size()));
        else notes.append(texts.at(i));
    }
    if (!notes.isEmpty()) structured.insert(QStringLiteral("notes"), notes);
    return structured;
}
} // namespace

QJsonObject structuredOf(const QJsonObject& result)
{
    return structuredOf(result, firstTextJson(result));
}

Server::Server(claude::ToolHost* host, QObject* parent) : QObject(parent), a_host(host)
{
    a_poll = new QTimer(this);
    a_poll->setInterval(1000);
    connect(a_poll, &QTimer::timeout, this, &Server::poll);
}

Server::~Server()
{
    // (The host may be gone already - the window closing: its asker for
    // this conversation finds the server gone and cancels, so it is left.)
    // The questions still open: unanswered.
    const auto pending = std::exchange(a_pending, {});
    for (const auto& done : pending) done(QJsonObject{{QStringLiteral("action"), QStringLiteral("cancel")}});
}

void Server::setCaller(quint64 caller)
{
    a_caller = caller;
    if (a_host == nullptr || caller == 0) return;
    QPointer<Server> self(this);
    a_host->setAsker(caller, [self](const QString& message, const QJsonObject& schema, std::function<void(const QJsonObject&)> done) {
        if (!self) {
            done(QJsonObject{{QStringLiteral("action"), QStringLiteral("cancel")}});
            return;
        }
        self->elicit(message, schema, std::move(done));
    });
}

bool Server::isNotification(const QJsonObject& message)
{
    return message.contains(QLatin1String("method")) && !message.contains(QLatin1String("id"));
}

void Server::send(const QJsonObject& message) const
{
    if (a_send) a_send(message);
}

bool isJsonAnswer(const QJsonObject& result)
{
    const QJsonDocument doc = firstTextJson(result);
    return doc.isObject() || doc.isArray();
}

QJsonObject Server::callResult(const QJsonObject& result) const
{
    // Structured where the answer is JSON, and an error (its {error}: shown
    // as its text anyway), not a text's {summary}: Claude Code gives the
    // model a result's structuredContent in place of its text - a text's
    // every quote and line break escaped in it (a netlist's \n, a dialog's
    // \"), 8.6 % longer (673 answers of the dock's sessions, 19 October) and
    // harder to read.
    // (Its first text read once: twice, a long answer's JSON - a model's
    // description, a dataset - was parsed twice at each call.)
    QJsonObject r = result;
    if (r.contains(QLatin1String("structuredContent"))) return r;
    const QJsonDocument first = firstTextJson(result);
    if (first.isObject() || first.isArray() || result.value(QLatin1String("isError")).toBool())
        r.insert(QStringLiteral("structuredContent"), structuredOf(result, first));
    return r;
}

void Server::handle(const QJsonObject& message, const Reply& reply)
{
    const QJsonValue id = message.value(QLatin1String("id"));
    const QString method = message.value(QLatin1String("method")).toString();
    // (A request's id is a string or a number, its method a text: a method
    // of 5 or null was taken for an answer to the server's own question,
    // and answered as one - {"id": 0, "result": {}} -, an id of {} given
    // back with initialize's answer.)
    if (message.contains(QLatin1String("id")) && !id.isString() && !id.isDouble() && !id.isNull()) {
        reply(failure(QJsonValue(QJsonValue::Null), -32600, QStringLiteral("Invalid Request: 'id' is a string or a number")));
        return;
    }
    if (message.contains(QLatin1String("method")) && !message.value(QLatin1String("method")).isString()) {
        reply(failure(id, -32600, QStringLiteral("Invalid Request: 'method' is the method's name, a text")));
        return;
    }
    // An answer to one of the server's own requests (a question asked).
    if (!message.contains(QLatin1String("method")) && message.contains(QLatin1String("id"))) {
        if (auto done = a_pending.take(idKey(id))) {
            if (message.contains(QLatin1String("error"))) done(QJsonObject{{QStringLiteral("action"), QStringLiteral("cancel")}});
            else done(message.value(QLatin1String("result")).toObject());
        }
        reply(response(QJsonValue(0), QJsonObject()));
        return;
    }
    if (method == QLatin1String("initialize")) {
        const QJsonObject params = message.value(QLatin1String("params")).toObject();
        a_canElicit = params.value(QLatin1String("capabilities")).toObject().contains(QLatin1String("elicitation"));
        a_initialized = true;
        QJsonObject result{
            {QStringLiteral("protocolVersion"), protocolVersionFor(params.value(QLatin1String("protocolVersion")))},
            {QStringLiteral("capabilities"),
             QJsonObject{{QStringLiteral("tools"), QJsonObject{{QStringLiteral("listChanged"), false}}},
                         {QStringLiteral("resources"), QJsonObject{{QStringLiteral("subscribe"), true}, {QStringLiteral("listChanged"), true}}}}},
            {QStringLiteral("serverInfo"), QJsonObject{{QStringLiteral("name"), a_host->serverName()}, {QStringLiteral("version"), QStringLiteral("1")}}}};
        const QString instructions = a_host->instructions();
        if (!instructions.isEmpty()) result.insert(QStringLiteral("instructions"), instructions);
        // What there is now: a change of it is told from here on.
        a_listVersion.clear();
        for (const QJsonValue& r : a_host->resources()) a_listVersion += r.toObject().value(QLatin1String("uri")).toString() + QLatin1Char('\n');
        if (a_send) a_poll->start();
        reply(response(id, result));
        return;
    }
    if (method == QLatin1String("notifications/cancelled")) {
        // A call of the client's it cancelled (the user stopped Claude): the
        // host stops what it waits on, and it is not answered. (Ignored, a
        // solve went on for minutes after its turn was stopped.)
        const QString key = idKey(message.value(QLatin1String("params")).toObject().value(QLatin1String("requestId")));
        if (const auto it = a_calls.constFind(key); it != a_calls.cend() && !a_cancelled.contains(key)) {
            const QString tool = it.value();
            a_cancelled.insert(key);
            a_host->cancelCall(a_caller, tool);
        }
        reply(response(id, QJsonObject()));
        return;
    }
    if (isNotification(message) || method == QLatin1String("ping")) {
        reply(response(id, QJsonObject()));
        return;
    }
    // (Its params, when given, an object: [1, 2] was read as no tool at all.)
    if (message.contains(QLatin1String("params")) && !message.value(QLatin1String("params")).isObject()) {
        reply(failure(id, -32602, QStringLiteral("Invalid params: 'params' is an object")));
        return;
    }
    const QJsonObject params = message.value(QLatin1String("params")).toObject();
    if (method == QLatin1String("tools/list")) {
        reply(response(id, {{QStringLiteral("tools"), a_host->tools()}}));
    } else if (method == QLatin1String("tools/call")) {
        if (!params.value(QLatin1String("name")).isString()
            || (params.contains(QLatin1String("arguments")) && !params.value(QLatin1String("arguments")).isObject())) {
            reply(failure(id, -32602, QStringLiteral("Invalid params: 'name' is the tool's name, 'arguments' an object")));
            return;
        }
        const QString tool = params.value(QLatin1String("name")).toString();
        QJsonObject arguments = params.value(QLatin1String("arguments")).toObject();
        // max_chars: the longest answer the caller wants, for every tool -
        // the server's, not the tool's: taken out before the tool sees it.
        int most = 0;
        if (arguments.contains(QLatin1String("max_chars"))) {
            const QJsonValue v = arguments.take(QLatin1String("max_chars"));
            if (!readMaxChars(v, &most)) {
                reply(response(id, QJsonObject{{QStringLiteral("content"),
                                                QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                                                       {QStringLiteral("text"), maxCharsRefusal(v)}}}},
                                               {QStringLiteral("isError"), true}}));
                return;
            }
        }
        const QString key = idKey(id);
        a_calls.insert(key, tool);
        QPointer<Server> self(this);
        auto done = [self, id, key, reply, most](const QJsonObject& result) {
            if (!self) return;
            self->a_calls.remove(key);
            // (Cancelled: nothing sent - its carrier told it is over.)
            if (self->a_cancelled.remove(key)) return reply(QJsonObject());
            reply(response(id, self->callResult(most > 0 ? trimmedTo(result, most) : result)));
        };
        if (a_call) a_call(tool, arguments, done);
        else a_host->callTool(tool, arguments, done);
    } else if (method == QLatin1String("resources/list")) {
        reply(response(id, {{QStringLiteral("resources"), a_host->resources()}}));
    } else if (method == QLatin1String("resources/templates/list")) {
        reply(response(id, {{QStringLiteral("resourceTemplates"), a_host->resourceTemplates()}}));
    } else if ((method == QLatin1String("resources/read") || method == QLatin1String("resources/subscribe")
                || method == QLatin1String("resources/unsubscribe"))
               && (!params.value(QLatin1String("uri")).isString() || params.value(QLatin1String("uri")).toString().isEmpty())) {
        // (Read, subscribe, unsubscribe: no uri was a subscription to "", a
        // read of " is not a Qucs-S resource".)
        reply(failure(id, -32602, QStringLiteral("Invalid params: 'uri' is the resource's URI (qucs://...)")));
    } else if (method == QLatin1String("resources/read")) {
        const QString uri = params.value(QLatin1String("uri")).toString();
        QString error;
        const QJsonArray contents = a_host->readResource(uri, &error);
        if (contents.isEmpty()) reply(failure(id, -32002, error.isEmpty() ? QStringLiteral("Resource not found: %1").arg(uri) : error));
        else reply(response(id, {{QStringLiteral("contents"), contents}}));
    } else if (method == QLatin1String("resources/subscribe")) {
        const QString uri = params.value(QLatin1String("uri")).toString();
        a_subscribed.insert(uri);
        a_versions.insert(uri, a_host->resourceVersion(uri));
        if (a_send) a_poll->start();
        reply(response(id, QJsonObject()));
    } else if (method == QLatin1String("resources/unsubscribe")) {
        const QString uri = params.value(QLatin1String("uri")).toString();
        a_subscribed.remove(uri);
        a_versions.remove(uri);
        reply(response(id, QJsonObject()));
    } else {
        reply(failure(id, -32601, QStringLiteral("Method not found: %1").arg(method)));
    }
}

void Server::poll()
{
    if (!a_send) return;
    for (const QString& uri : std::as_const(a_subscribed)) {
        const QString version = a_host->resourceVersion(uri);
        if (version == a_versions.value(uri)) continue;
        a_versions.insert(uri, version);
        send({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
              {QStringLiteral("method"), QStringLiteral("notifications/resources/updated")},
              {QStringLiteral("params"), QJsonObject{{QStringLiteral("uri"), uri}}}});
    }
    if (!a_initialized) return;
    QString list;
    for (const QJsonValue& r : a_host->resources()) list += r.toObject().value(QLatin1String("uri")).toString() + QLatin1Char('\n');
    if (list != a_listVersion) {
        a_listVersion = list;
        send({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("method"), QStringLiteral("notifications/resources/list_changed")}});
    }
}

void Server::elicit(const QString& message, const QJsonObject& schema, std::function<void(const QJsonObject&)> done)
{
    if (!a_canElicit || !a_send) {
        done(QJsonObject{{QStringLiteral("action"), QStringLiteral("cancel")}});
        return;
    }
    const QString id = QStringLiteral("qucs-ask-%1").arg(a_nextRequest++);
    a_pending.insert(id, std::move(done));
    // Unanswered for ten minutes: taken as cancelled.
    QPointer<Server> self(this);
    QTimer::singleShot(10 * 60 * 1000, this, [self, id] {
        if (!self) return;
        if (auto d = self->a_pending.take(id)) d(QJsonObject{{QStringLiteral("action"), QStringLiteral("cancel")}});
    });
    send({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
          {QStringLiteral("id"), id},
          {QStringLiteral("method"), QStringLiteral("elicitation/create")},
          {QStringLiteral("params"), QJsonObject{{QStringLiteral("message"), message}, {QStringLiteral("requestedSchema"), schema}}}});
}

} // namespace qucs_s::mcp

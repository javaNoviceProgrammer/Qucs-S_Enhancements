/*
 * test_rf25_fuzz.cpp - RF 2.5D fuzzed: random models through the tab's own
 * solve (rf25/rf25_solve.h's solveModel()), and model files mutated through
 * the loader and that solve. Whatever a model is, the answer is a solve or a
 * reason: no crash, no hang past a stop, no answer that is not finite.
 *
 * A short pass of a fixed seed here; longer ones by QUCS_FUZZ_SECONDS, from
 * QUCS_FUZZ_SEED (each case says its seed on stderr before it runs, so that
 * one that brings the program down can be run again alone:
 * QUCS_FUZZ_SEED=<seed> QUCS_FUZZ_CASES=1, its file written to QUCS_FUZZ_DUMP's folder).
 */
#include <QtTest>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "bounded_run.h"
#include "layout.h"
#include "rf25/rf25_edb.h"
#include "rf25/rf25_model.h"
#include "rf25/rf25_solve.h"
#include "rf25/rf25_stackfile.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>

namespace rf = qucs_s::rf25;

namespace {

/// Whether this build is a sanitized one (QUCS_TEST_SLOW: its path in any).
bool slowBuild()
{
    if (qEnvironmentVariableIsSet("QUCS_TEST_SLOW")) return true;
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
    return false;
}

qucs_s::layout::Layout nothingRead()
{
    qucs_s::layout::Layout empty;
    qucs_s::layout::Cell top;
    top.name = QStringLiteral("TOP");
    empty.cells << top;
    empty.byName.insert(top.name, 0);
    return empty;
}

/// A random model's maker: mostly what a user draws, now and then what no
/// one would - a layer of no thickness, a shape of none, a port off every
/// conductor, a frequency of nought.
class Maker
{
public:
    explicit Maker(quint64 seed) : g(seed) {}

    double uniform(double a, double b) { return std::uniform_real_distribution<double>(a, b)(g); }
    int integer(int a, int b) { return std::uniform_int_distribution<int>(a, b)(g); }
    bool chance(double p) { return uniform(0, 1) < p; }
    template <class T> T pick(const QList<T>& from) { return from.at(integer(0, int(from.size()) - 1)); }

    /// A length in µm as the model writes it: mostly between \a a and \a b,
    /// now and then nought, a hair, a great deal, below nought or no number.
    QString length(double a, double b)
    {
        if (chance(0.04)) return pick(QList<QString>{QStringLiteral("0"), QStringLiteral("1e-6[um]"), QStringLiteral("1e5[um]"),
                                                     QStringLiteral("-10[um]"), QStringLiteral("x"), QString()});
        return QStringLiteral("%1[um]").arg(uniform(a, b), 0, 'g', 6);
    }
    QString number(double a, double b)
    {
        if (chance(0.03)) return pick(QList<QString>{QStringLiteral("0"), QStringLiteral("-1"), QStringLiteral("1e12"), QStringLiteral("nan"), QString()});
        return QString::number(uniform(a, b), 'g', 6);
    }

    QJsonObject node(const QString& type, const QString& tag, const QString& label, const QJsonObject& props = {}, const QJsonArray& children = {})
    {
        QJsonObject n{{"type", type}, {"tag", tag}, {"label", label}};
        if (!props.isEmpty()) n.insert("properties", props);
        if (!children.isEmpty()) n.insert("children", children);
        return n;
    }

    QJsonObject model()
    {
        metals.clear();
        dielectrics.clear();
        vias.clear();
        rects.clear();
        rectLayers.clear();
        QJsonArray stack;
        const bool ground = !chance(0.1);
        if (ground) {
            const QString kind = pick(QList<QString>{QStringLiteral("perfect"), QStringLiteral("perfect"), QStringLiteral("metal"), QStringLiteral("impedance"),
                                                     QStringLiteral("open")});
            stack << node("rf_ground", "gnd", "Ground", {{"kind", kind}, {"sigma", number(1e6, 6e7)}, {"impedance", number(0, 50)}});
        }
        const int layers = integer(1, 4);
        for (int i = 0; i < layers; ++i) {
            const bool substrate = i == 0 && chance(0.6);
            const QString name = substrate ? QStringLiteral("SUB") : QStringLiteral("D%1").arg(i);
            QJsonObject p{{"thickness", length(0.5, 300)}, {"epsr", number(1, 12)}};
            if (chance(0.4)) p.insert("tand", number(0, 0.05));
            if (chance(0.2)) p.insert("sigma", number(0, 10));
            if (chance(0.1)) p.insert("dispersion", "djordjevic_sarkar");
            if (chance(0.06)) p.insert("epsz", number(2, 12));
            if (chance(0.04)) p.insert("mur", number(1, 5));
            if (chance(0.3)) p.insert("beyond", number(1, 4));
            stack << node(substrate ? "rf_substrate" : "rf_dielectric", name.toLower(), name, p);
            dielectrics << name;
            if (chance(0.75) || i + 1 == layers) {
                const QString metal = QStringLiteral("M%1").arg(metals.size() + 1);
                QJsonObject m{{"thickness", length(0, 10)}, {"sigma", number(1e6, 6e7)}};
                m.insert("model", pick(QList<QString>{QStringLiteral("automatic"), QStringLiteral("sheet"), QStringLiteral("faces")}));
                if (chance(0.1)) m.insert("roughness", length(0, 2));
                stack << node("rf_metal", metal.toLower(), metal, m);
                metals << metal;
            }
        }
        // Vias between metals, or from the ground.
        const int nv = integer(0, 2);
        for (int i = 0; i < nv && !metals.isEmpty(); ++i) {
            QString from = chance(0.4) && ground ? QStringLiteral("ground") : pick(metals);
            QString to = pick(metals);
            if (chance(0.05)) to = QStringLiteral("nowhere");
            const QString name = QStringLiteral("V%1").arg(i + 1);
            stack << node("rf_via", name.toLower(), name, {{"from", from}, {"to", to}, {"sigma", number(1e6, 6e7)}, {"fill", number(0.2, 1)}});
            vias << name;
        }
        if (chance(0.7)) {
            QJsonObject c{{"kind", chance(0.8) ? "open" : "perfect"}};
            if (c.value("kind") == QStringLiteral("perfect") || chance(0.2)) c.insert("height", length(10, 500));
            if (chance(0.1)) {
                c.insert("walls", true);
                c.insert("box_x0", length(-800, -100));
                c.insert("box_y0", length(-800, -100));
                c.insert("box_x1", length(100, 1200));
                c.insert("box_y1", length(100, 1200));
            }
            stack << node("rf_cover", "cov", "Cover", c);
        }

        QJsonArray shapes;
        const int ns = integer(1, 5);
        for (int i = 0; i < ns; ++i) shapes << shape(i);
        if (chance(0.15) && metals.size() >= 1) {
            const QRectF a = rects.isEmpty() ? QRectF(0, 0, 100, 100) : pick(rects);
            const QRectF b = rects.isEmpty() ? QRectF(300, 0, 100, 100) : pick(rects);
            shapes << node("rf_bondwire", QStringLiteral("bw%1").arg(i()), "wire",
                           {{"from_metal", pick(metals)}, {"x0", length(a.center().x(), a.center().x())}, {"y0", length(a.center().y(), a.center().y())},
                            {"to_metal", pick(metals)}, {"x1", length(b.center().x(), b.center().x())}, {"y1", length(b.center().y(), b.center().y())},
                            {"height", length(20, 200)}, {"diameter", length(10, 30)}, {"profile", chance(0.5) ? "arc" : "ball"}});
        }
        // Dielectric shapes: layers that end.
        for (const QString& d : std::as_const(dielectrics))
            if (chance(0.25)) {
                const double x0 = uniform(-300, 200), y0 = uniform(-300, 200);
                shapes << node("rf_shape", QStringLiteral("e%1").arg(i()), "ended",
                               {{"layer", d}, {"shape", "rectangle"}, {"anchor", "corner"}, {"x", length(x0, x0)}, {"y", length(y0, y0)},
                                {"width", length(50, 900)}, {"height", length(50, 900)}});
            }
        QJsonObject processing;
        if (chance(0.15)) {
            processing.insert("symmetry", chance(0.5) ? "x" : "y");
            processing.insert("symmetry_at", length(-50, 150));
            if (chance(0.3)) processing.insert("symmetry_wall", "electric");
        }
        for (const char* flag : {"merge", "heal", "simplify", "snap", "drop_slivers"})
            if (chance(0.15)) processing.insert(flag, chance(0.5));

        const bool wave = chance(0.45);
        if (processing.contains("symmetry") && !wave && chance(0.9)) processing.remove("symmetry");
        QJsonArray ports;
        const int np = wave ? (chance(0.9) ? integer(1, 3) : 0) : integer(0, 3);
        for (int k = 0; k < np && !metals.isEmpty(); ++k) {
            const int which = rects.isEmpty() ? -1 : integer(0, int(rects.size()) - 1);
            const QRectF r = which < 0 ? QRectF(0, 0, 100, 50) : rects.at(which);
            const QString on = which < 0 ? pick(metals) : rectLayers.at(which);
            // On an edge mostly; now and then anywhere.
            QPointF at = pick(QList<QPointF>{QPointF(r.left(), r.center().y()), QPointF(r.right(), r.center().y()),
                                             QPointF(r.center().x(), r.top()), QPointF(r.center().x(), r.bottom())});
            if (chance(0.1)) at = QPointF(uniform(-500, 500), uniform(-500, 500));
            if (chance(0.25) && metals.size() >= 1) {
                QJsonObject p{{"x", length(at.x(), at.x())}, {"y", length(at.y(), at.y())}, {"to", on}};
                if (chance(0.5)) p.insert("from", chance(0.3) ? QStringLiteral("ground") : pick(metals));
                if (chance(0.2)) {
                    p.insert("element", "lumped");
                    p.insert("r", number(0, 100));
                    p.insert("c", number(0, 1e-12));
                }
                ports << node("rf_internal_port", QStringLiteral("ip%1").arg(i()), QStringLiteral("P%1").arg(k + 1), p);
            } else {
                QJsonObject p{{"conductor", chance(0.95) ? on : pick(metals)}, {"x", length(at.x(), at.x())}, {"y", length(at.y(), at.y())}};
                p.insert("facing", chance(0.7) ? QStringLiteral("auto")
                                               : pick(QList<QString>{QStringLiteral("+x"), QStringLiteral("-x"), QStringLiteral("+y"), QStringLiteral("-y")}));
                p.insert("return", chance(0.05) ? QStringLiteral("terminals") : chance(0.5) ? QStringLiteral("ground") : QStringLiteral("beside"));
                p.insert("impedance", number(10, 100));
                if (chance(0.1)) p.insert("deembed", length(10, 200));
                ports << node("rf_edge_port", QStringLiteral("ep%1").arg(i()), QStringLiteral("P%1").arg(k + 1), p);
            }
        }
        if (chance(0.1) && !metals.isEmpty() && !rects.isEmpty()) {
            const QRectF r = pick(rects);
            ports << node("rf_return", QStringLiteral("rt%1").arg(i()), "G",
                          {{"conductor", pick(metals)}, {"x", length(r.center().x(), r.center().x())}, {"y", length(r.center().y(), r.center().y())}});
        }

        // Small meshes: the fuzzing is of what is solved, not how long.
        QJsonObject mesh{{"cells_across", integer(0, 5)}, {"maximum", length(15, 200)}, {"most_cells", integer(40, slowBuild() ? 250 : 500)},
                         {"most_panels", integer(500, slowBuild() ? 1500 : 3000)}};
        if (chance(0.2)) mesh.insert("stretch", number(1, 8));
        if (chance(0.2)) mesh.insert("edges", chance(0.5));
        if (chance(0.1)) mesh.insert("skin", integer(0, 3));
        QJsonObject study{{"kind", wave ? "full_wave" : "quasi_static"}, {"points", integer(1, 3)}};
        const double f0 = std::pow(10.0, uniform(6, 10.5));
        study.insert("from", chance(0.05) ? QStringLiteral("0") : QStringLiteral("%1").arg(f0, 0, 'g', 4));
        study.insert("to", QStringLiteral("%1").arg(f0 * uniform(chance(0.05) ? 0.5 : 1, 4), 0, 'g', 4));
        if (wave) study.insert("matrix", pick(QList<QString>{QStringLiteral("automatic"), QStringLiteral("dense"), QStringLiteral("compressed")}));

        return QJsonObject{{"format", "qucs-s rf 2.5d 1"},
                           {"tree", node("rf_model", "model", "Model", {{"description", "fuzz"}},
                                         QJsonArray{node("rf_parameters", "par", "Parameters", {{"rows", QJsonArray{}}}),
                                                    node("rf_stack", "stack", "Stack", {}, stack),
                                                    node("rf_layout", "layout", "Layout", {{"unit", "1[um]"}},
                                                         QJsonArray{node("rf_processing", "proc", "Processing", processing),
                                                                    node("rf_shapes", "shapes", "Shapes", {}, shapes),
                                                                    node("rf_layer_map", "layer_map", "Layer map"), node("rf_cutout", "cutout", "Cutout")}),
                                                    node("rf_ports", "ports", "Ports", {}, ports), node("rf_mesh", "mesh", "Mesh", mesh),
                                                    node("rf_study", "study", "Study", study), node("rf_results", "results", "Results"),
                                                    node("rf_exports", "exports", "Exports")})}};
    }

    QStringList metals, dielectrics, vias;
    QList<QRectF> rects;
    QStringList rectLayers;   ///< each rectangle's layer

private:
    std::mt19937_64 g;
    int counter = 0;
    int i() { return ++counter; }

    QJsonObject shape(int k)
    {
        QString layer = metals.isEmpty() ? QStringLiteral("M1") : pick(metals);
        if (chance(0.1) && !vias.isEmpty()) layer = pick(vias);
        if (chance(0.03)) layer = QStringLiteral("NOPE");
        const QString tag = QStringLiteral("s%1").arg(i());
        const double x = uniform(-300, 300), y = uniform(-300, 300);
        const QString kind = pick(QList<QString>{QStringLiteral("rectangle"), QStringLiteral("rectangle"), QStringLiteral("rectangle"),
                                                 QStringLiteral("polygon"), QStringLiteral("path"), QStringLiteral("circle"), QStringLiteral("ring"),
                                                 QStringLiteral("via")});
        QJsonObject p{{"layer", layer}, {"shape", kind}};
        if (kind == QStringLiteral("rectangle")) {
            const double w = chance(0.05) ? uniform(0, 1) : uniform(5, 800), h = chance(0.05) ? uniform(0, 1) : uniform(5, 400);
            p.insert("anchor", chance(0.8) ? "corner" : "centre");
            p.insert("x", length(x, x));
            p.insert("y", length(y, y));
            p.insert("width", length(w, w));
            p.insert("height", length(h, h));
            if (metals.contains(layer)) {
                rects << (p.value("anchor") == QStringLiteral("corner") ? QRectF(x, y, w, h) : QRectF(x - w / 2, y - h / 2, w, h));
                rectLayers << layer;
            }
        } else if (kind == QStringLiteral("polygon") || kind == QStringLiteral("path")) {
            QJsonArray points;
            const int n = integer(kind == QStringLiteral("path") ? 2 : 3, 8);
            double px = x, py = y;
            for (int j = 0; j < n; ++j) {
                if (chance(0.7)) {
                    // Manhattan or at 45 degrees, as drawn.
                    const double step = uniform(5, 300);
                    const int dir = integer(0, 7);
                    px += step * std::cos(dir * M_PI / 4);
                    py += step * std::sin(dir * M_PI / 4);
                } else if (chance(0.1)) {
                    // A repeated point.
                } else {
                    px = uniform(-400, 400);
                    py = uniform(-400, 400);
                }
                points << QJsonArray{length(px, px), length(py, py)};
            }
            p.insert("points", points);
            if (kind == QStringLiteral("path")) {
                p.insert("path_width", length(2, 80));
                p.insert("ends", pick(QList<QString>{QStringLiteral("flush"), QStringLiteral("round"), QStringLiteral("extended")}));
            }
        } else {
            const double r = uniform(2, 200);
            p.insert("x", length(x, x));
            p.insert("y", length(y, y));
            p.insert("radius", length(r, r));
            if (kind == QStringLiteral("via")) p.insert("size", length(5, 60));
            if (kind == QStringLiteral("ring")) p.insert("inner_radius", length(0, r * 1.2));
        }
        Q_UNUSED(k);
        return node("rf_shape", tag, QStringLiteral("shape"), p);
    }
};

/// \a json with \a n of its properties made something else - a word, an
/// empty one, no number, a number past every bound, another type -, or a
/// node dropped or doubled.
QJsonValue mutated(const QJsonValue& v, std::mt19937_64& g, double p)
{
    std::uniform_real_distribution<double> u(0, 1);
    const QList<QJsonValue> odd{QJsonValue(QString()), QJsonValue(QStringLiteral("-1")), QJsonValue(QStringLiteral("0")), QJsonValue(QStringLiteral("1e308")),
                                QJsonValue(QStringLiteral("-1e308")), QJsonValue(QStringLiteral("nan")), QJsonValue(QStringLiteral("inf")),
                                QJsonValue(QStringLiteral("1/0")), QJsonValue(QStringLiteral("abc")), QJsonValue(QStringLiteral("1[um")),
                                QJsonValue(QStringLiteral("((")), QJsonValue(QStringLiteral("1e-300")), QJsonValue(1e300), QJsonValue(-7),
                                QJsonValue(true), QJsonValue(QJsonArray{}), QJsonValue(QJsonObject{}), QJsonValue(QJsonValue::Null)};
    if (v.isObject()) {
        QJsonObject o = v.toObject();
        for (const QString& k : o.keys()) {
            if (k == QStringLiteral("type") && u(g) > p * 0.2) continue;
            if (u(g) < p) o.insert(k, odd.at(int(u(g) * odd.size()) % odd.size()));
            else o.insert(k, mutated(o.value(k), g, p));
        }
        return o;
    }
    if (v.isArray()) {
        QJsonArray a = v.toArray();
        if (!a.isEmpty() && u(g) < p) a.removeAt(int(u(g) * a.size()) % a.size());
        if (!a.isEmpty() && u(g) < p) a.append(a.at(int(u(g) * a.size()) % a.size()));
        for (int i = 0; i < a.size(); ++i) a[i] = mutated(a.at(i), g, p);
        return a;
    }
    return v;
}

bool finite(const QList<QList<double>>& m)
{
    for (const auto& r : m)
        for (const double x : r)
            if (!std::isfinite(x)) return false;
    return true;
}

bool finite(const QList<QList<QList<std::complex<double>>>>& m)
{
    for (const auto& f : m)
        for (const auto& r : f)
            for (const std::complex<double>& x : r)
                if (!std::isfinite(x.real()) || !std::isfinite(x.imag())) return false;
    return true;
}

/// \a text with its bytes and lines changed: a byte flipped or dropped, a
/// line dropped, doubled or swapped for a word, the end cut.
QByteArray garbled(QByteArray text, std::mt19937_64& g)
{
    const QList<QByteArray> words{"", "-1", "0", "nan", "1e308", "<", ">", "</Layer>", "<Layer>", "\"", "'", "$begin 'x'", "$end 'x'",
                                  "layer", "define", "=", "(", ")", "1/0", "\xff\xfe", "Thickness=\"\"", "Name=\"\""};
    const int edits = 1 + int(g() % 6);
    for (int e = 0; e < edits && !text.isEmpty(); ++e) {
        const qsizetype at = qsizetype(g() % quint64(text.size()));
        switch (g() % 6) {
        case 0: text[at] = char(g() % 256); break;
        case 1: text.remove(at, 1 + qsizetype(g() % 40)); break;
        case 2: text.insert(at, words.at(int(g() % words.size()))); break;
        case 3: {
            const qsizetype a = text.lastIndexOf('\n', at), b = text.indexOf('\n', at);
            if (a >= 0 && b > a) text.insert(b, text.mid(a, b - a));
            break;
        }
        case 4: {
            const qsizetype a = text.lastIndexOf('\n', at), b = text.indexOf('\n', at);
            if (a >= 0 && b > a) text.remove(a, b - a);
            break;
        }
        default: text.truncate(at); break;
        }
    }
    return text;
}

/// What a case came to.
struct Outcome {
    QString kind;      ///< "solved", "refused", "unreadable", "stopped"
    QString finding;   ///< empty: none
    QString problem;   ///< a refused one's reason
    QStringList said;  ///< the model's own problems, as its tab lists them
    double seconds = 0;
};

/// \a json loaded and solved as the tab would, a stop after \a limit seconds.
Outcome run(const QByteArray& json, double limit)
{
    Outcome out;
    QString error;
    const std::optional<rf::Model> model = rf::Model::fromJson(json, &error);
    if (!model) {
        out.kind = QStringLiteral("unreadable");
        return out;
    }
    out.said = model->problems();
    rf::SolveJob job;
    std::mutex lock;
    std::condition_variable wake;
    bool done = false;
    std::thread watch([&] {
        std::unique_lock<std::mutex> l(lock);
        if (!wake.wait_for(l, std::chrono::milliseconds(qint64(limit * 1000)), [&] { return done; })) job.stop = true;
    });
    QElapsedTimer t;
    t.start();
    const rf::ModelSolution sol = rf::solveModel(job, *model, nothingRead(), QStringLiteral("none"), QDir::tempPath());
    out.seconds = t.elapsed() / 1e3;
    {
        std::lock_guard<std::mutex> l(lock);
        done = true;
    }
    wake.notify_all();
    watch.join();
    // (A stop is heeded within a while: past three times the limit and ten
    //  seconds, it was not.)
    if (out.seconds > 3 * limit + 10) out.finding = QStringLiteral("not stopped: %1 s after a stop at %2 s").arg(out.seconds, 0, 'f', 1).arg(limit);
    if (sol.stopped || job.stop.load()) {
        out.kind = QStringLiteral("stopped");
        return out;
    }
    if (!sol.ok()) {
        out.kind = QStringLiteral("refused");
        out.problem = sol.problem;
        if (qEnvironmentVariableIsSet("QUCS_FUZZ_VERBOSE")) fprintf(stderr, "rf25 fuzz refused: %s\n", qPrintable(sol.problem.left(160)));
        if (sol.problem.trimmed().isEmpty()) out.finding = QStringLiteral("no answer and no reason");
        return out;
    }
    out.kind = QStringLiteral("solved");
    if (sol.extraction && (!finite(sol.extraction->maxwell) || !finite(sol.extraction->c)))
        out.finding = QStringLiteral("a capacitance not finite");
    if (sol.wave && (!finite(sol.wave->z) || !finite(sol.wave->s))) out.finding = QStringLiteral("a Z or S not finite");
    if (sol.inductance && sol.inductance->ok() && !(std::isfinite(sol.inductance->l) && std::isfinite(sol.inductance->rDc)))
        out.finding = QStringLiteral("an inductance not finite");
    return out;
}

} // namespace

class TestRf25Fuzz : public QObject
{
    Q_OBJECT

    QList<QString> findings;
    QMap<QString, int> kinds;

    /// Cases from the seed until \a cases are done or \a seconds are up.
    void fuzz(bool mutate, int cases, double seconds)
    {
        const quint64 first = qEnvironmentVariableIsSet("QUCS_FUZZ_SEED") ? qEnvironmentVariable("QUCS_FUZZ_SEED").toULongLong() : 20261130;
        // (A case stopped after this: under the sanitizers, in the short
        //  pass ctest runs, sooner - one of its six took the whole 90 s.)
        const double limit = slowBuild() ? (seconds > 0 ? 90 : 40) : 30;
        QElapsedTimer t;
        t.start();
        int n = 0;
        for (quint64 seed = first; n < cases || (seconds > 0 && t.elapsed() < seconds * 1000); ++seed, ++n) {
            if (seconds > 0 && t.elapsed() >= seconds * 1000) break;
            Maker maker(seed);
            QJsonValue tree = maker.model();
            QByteArray json;
            if (mutate) {
                std::mt19937_64 g(seed * 7919 + 1);
                tree = mutated(tree, g, std::uniform_real_distribution<double>(0.02, 0.15)(g));
                json = QJsonDocument(tree.toObject()).toJson(QJsonDocument::Compact);
                // Now and then the bytes themselves cut or changed.
                if (g() % 8 == 0 && json.size() > 10) json.truncate(int(g() % json.size()));
                if (g() % 8 == 0 && !json.isEmpty()) json[int(g() % json.size())] = char(g() % 256);
            } else {
                json = QJsonDocument(tree.toObject()).toJson(QJsonDocument::Compact);
            }
            fprintf(stderr, "rf25 fuzz %s seed %llu\n", mutate ? "mutated" : "model", static_cast<unsigned long long>(seed));
            fflush(stderr);
            // (QUCS_FUZZ_DUMP: each case's file written before it is solved,
            //  for one that brings the program down or holds too much.)
            if (qEnvironmentVariableIsSet("QUCS_FUZZ_DUMP")) {
                QFile f(QStringLiteral("%1/rf25_fuzz_%2_%3.qrf25").arg(qEnvironmentVariable("QUCS_FUZZ_DUMP")).arg(mutate ? "m" : "g").arg(seed));
                if (f.open(QIODevice::WriteOnly)) f.write(json);
            }
            const Outcome o = run(json, limit);
            kinds[o.kind] += 1;
            if (!o.finding.isEmpty()) {
                findings << QStringLiteral("%1 seed %2: %3").arg(mutate ? "mutated" : "model").arg(seed).arg(o.finding);
                fprintf(stderr, "rf25 fuzz FINDING %s\n", qPrintable(findings.last()));
                if (qEnvironmentVariableIsSet("QUCS_FUZZ_KEEP")) {
                    QFile f(QStringLiteral("%1/rf25_fuzz_%2_%3.qrf25").arg(qEnvironmentVariable("QUCS_FUZZ_KEEP")).arg(mutate ? "m" : "g").arg(seed));
                    if (f.open(QIODevice::WriteOnly)) f.write(json);
                }
            }
        }
        QStringList said;
        for (auto it = kinds.cbegin(); it != kinds.cend(); ++it) said << QStringLiteral("%1 %2").arg(it.value()).arg(it.key());
        fprintf(stderr, "rf25 fuzz %s: %d case(s) in %.0f s: %s\n", mutate ? "mutated" : "models", n, t.elapsed() / 1e3, qPrintable(said.join(", ")));
    }

private slots:
    // What the fuzzing found, cut down to what it takes, each solved or
    // refused at once in a little memory:
    // - a metal 1e-300 m thick solved as its two faces: its line's corner
    //   cells were halved till their midpoint was their end, the same width
    //   inserted for ever (9 GB in seconds);
    // - a dielectric of eps_r 1e300 at 0.35 GHz, and of 1e6 at 100 GHz: the
    //   wavelength in it a hair, a path 0.1 m long cut into ten billion
    //   cells one by one before they were counted (20 GB);
    // - a bond wire with an end at y -1e308 µm: a path some 1e302 m long
    //   stepped through in cells (10 GB).
    void whatTheFuzzingFoundIsSolvedAtOnce()
    {
        const auto model = [](const QJsonArray& stack, const QJsonArray& shapes, const QJsonObject& mesh, const QJsonObject& study,
                              const QJsonArray& ports = {}) {
            Maker m(1);
            return QJsonDocument(QJsonObject{
                                     {"format", "qucs-s rf 2.5d 1"},
                                     {"tree", m.node("rf_model", "model", "Model", {},
                                                     QJsonArray{m.node("rf_stack", "stack", "Stack", {}, stack),
                                                                m.node("rf_layout", "layout", "Layout", {{"unit", "1[um]"}},
                                                                       QJsonArray{m.node("rf_shapes", "shapes", "Shapes", {}, shapes)}),
                                                                m.node("rf_ports", "ports", "Ports", {}, ports), m.node("rf_mesh", "mesh", "Mesh", mesh),
                                                                m.node("rf_study", "study", "Study", study)})}})
                .toJson(QJsonDocument::Compact);
        };
        Maker m(1);
        const QJsonObject ground = m.node("rf_ground", "gnd", "Ground", {{"kind", "perfect"}});
        // The metal of a hair's thickness.
        const QByteArray thin =
            model(QJsonArray{ground, m.node("rf_substrate", "sub", "SUB", {{"epsr", "3.08364"}, {"thickness", "5.83612[um]"}}),
                             m.node("rf_metal", "m1", "M1", {{"model", "faces"}, {"sigma", "2.0527e+07"}, {"thickness", "1e-300"}})},
                  QJsonArray{m.node("rf_shape", "s1", "r", {{"layer", "M1"}, {"shape", "rectangle"}, {"anchor", "corner"}, {"x", "15.8855[um]"},
                                                          {"y", "265.444[um]"}, {"width", "405.231[um]"}, {"height", "237.024[um]"}})},
                  {{"cells_across", 1}, {"maximum", "186.223[um]"}}, {{"kind", "quasi_static"}, {"from", "3.525e+08"}, {"to", "8.487e+08"}});
        // The path in a permittivity past any material's, and in one of a
        // million at 100 GHz.
        const auto far = [&](const QString& epsr, const QString& f) {
            return model(QJsonArray{ground, m.node("rf_dielectric", "d1", "D1", {{"epsr", epsr}, {"thickness", "218.849[um]"}}),
                                    m.node("rf_metal", "m1", "M1", {{"model", "sheet"}, {"sigma", "5e7"}, {"thickness", "1[um]"}})},
                         QJsonArray{m.node("rf_shape", "s1", "p", {{"layer", "M1"}, {"shape", "path"}, {"path_width", "19.9707[um]"}, {"ends", "flush"},
                                                                 {"points", QJsonArray{QJsonArray{"334.363[um]", "1e5[um]"}, QJsonArray{"-59.7201[um]", "-206.577[um]"}}}})},
                         {{"cells_across", 0}, {"maximum", "79.0452[um]"}, {"most_cells", 70}}, {{"kind", "full_wave"}, {"from", f}, {"to", f}, {"points", 1}},
                         QJsonArray{m.node("rf_internal_port", "p1", "P1", {{"to", "M1"}, {"x", "-59.7201[um]"}, {"y", "-206.577[um]"}})});
        };
        // A metal 1e308 m thick, under a layer that ends: every height above
        // it past what a height's key holds. (Refused for the metal itself,
        // not the room beside its faces, as thick, after it.) And thinner
        // than nothing, which was taken as a sheet.
        const QByteArray thick =
            model(QJsonArray{ground, m.node("rf_substrate", "sub", "SUB", {{"epsr", "2.5"}, {"beyond", "1.6"}, {"thickness", "1e5[um]"}}),
                             m.node("rf_metal", "m1", "M1", {{"model", "faces"}, {"sigma", "2.3e7"}, {"thickness", "1e308"}}),
                             m.node("rf_dielectric", "d2", "D2", {{"epsr", "10.254"}, {"thickness", "241.224[um]"}}),
                             m.node("rf_metal", "m2", "M2", {{"model", "automatic"}, {"sigma", "3.5e7"}, {"thickness", "9.58[um]"}})},
                  QJsonArray{m.node("rf_shape", "s1", "r", {{"layer", "M2"}, {"shape", "rectangle"}, {"x", "219.504[um]"}, {"y", "46.353[um]"},
                                                          {"width", "0.180921[um]"}, {"height", "95.0143[um]"}}),
                             m.node("rf_shape", "e2", "ended", {{"layer", "SUB"}, {"shape", "rectangle"}, {"anchor", "corner"}, {"x", "-115.984[um]"},
                                                              {"y", "-127.554[um]"}, {"width", "536.783[um]"}, {"height", "408.862[um]"}})},
                  {{"cells_across", 4}, {"maximum", "106.986[um]"}, {"most_cells", 433}}, {{"kind", "quasi_static"}, {"from", "5.55e+09"}, {"to", "2.164e+10"}, {"points", 3}});
        // The same stack with one layer thinner than nothing: the substrate,
        // the metal or the dielectric (each refused, not only the metal).
        const auto minus = [&](const QString& sub, const QString& m1, const QString& d2) {
            return model(QJsonArray{ground, m.node("rf_substrate", "sub", "SUB", {{"epsr", "2.5"}, {"beyond", "1.6"}, {"thickness", sub}}),
                                    m.node("rf_metal", "m1", "M1", {{"model", "faces"}, {"sigma", "2.3e7"}, {"thickness", m1}}),
                                    m.node("rf_dielectric", "d2", "D2", {{"epsr", "10.254"}, {"thickness", d2}}),
                                    m.node("rf_metal", "m2", "M2", {{"model", "automatic"}, {"sigma", "3.5e7"}, {"thickness", "9.58[um]"}})},
                         QJsonArray{m.node("rf_shape", "s1", "r", {{"layer", "M2"}, {"shape", "rectangle"}, {"x", "219.504[um]"}, {"y", "46.353[um]"},
                                                                 {"width", "0.180921[um]"}, {"height", "95.0143[um]"}}),
                                    m.node("rf_shape", "e2", "ended", {{"layer", "SUB"}, {"shape", "rectangle"}, {"anchor", "corner"}, {"x", "-115.984[um]"},
                                                                     {"y", "-127.554[um]"}, {"width", "536.783[um]"}, {"height", "408.862[um]"}})},
                         {{"cells_across", 4}, {"maximum", "106.986[um]"}, {"most_cells", 433}}, {{"kind", "quasi_static"}, {"from", "5.55e+09"}, {"to", "2.164e+10"}, {"points", 3}});
        };
        const QString sub = QStringLiteral("1e5[um]"), m1 = QStringLiteral("1[um]"), d2 = QStringLiteral("241.224[um]"), below = QStringLiteral("-1e308");
        // A ring 0.05 µm wide on a metal over a dielectric that ends, as
        // fuzzed: the ended dielectric's panels, graded about the ring's
        // 14,000 edges each read at every point, took minutes to plan, and a
        // stop at 30 s was heeded at 121 s. Refused, as more panels than
        // its most, in a second.
        const QByteArray fineRing =
            "{\"format\":\"qucs-s rf 2.5d 1\",\"tree\":{\"children\":[{\"label\":\"Parameters\",\"properties\":{\"rows\":[]},\"tag\""
            ":\"par\",\"type\":\"rf_parameters\"},{\"children\":[{\"label\":\"Ground\",\"properties\":{\"impedance\":\"45.7649\",\""
            "kind\":\"impedance\",\"sigma\":\"1.92518e+07\"},\"tag\":\"gnd\",\"type\":\"rf_ground\"},{\"label\":\"D0\",\"properties"
            "\":{\"beyond\":\"1.81075\",\"epsr\":\"7.2034\",\"sigma\":\"1.26306\",\"tand\":\"0.0382587\",\"thickness\":\"215.704[um"
            "]\"},\"tag\":\"d0\",\"type\":\"rf_dielectric\"},{\"label\":\"M1\",\"properties\":{\"model\":\"automatic\",\"sigma\":\""
            "4.05674e+06\",\"thickness\":\"1.63579[um]\"},\"tag\":\"m1\",\"type\":\"rf_metal\"},{\"label\":\"D1\",\"properties\":{\""
            "epsr\":\"9.84019\",\"sigma\":\"5.08247\",\"thickness\":\"217.817[um]\"},\"tag\":\"d1\",\"type\":\"rf_dielectric\"},{\""
            "label\":\"M2\",\"properties\":{\"model\":\"faces\",\"sigma\":\"4.36605e+07\",\"thickness\":\"7.44817[um]\"},\"tag\":\""
            "m2\",\"type\":\"rf_metal\"},{\"label\":\"D2\",\"properties\":{\"epsr\":\"9.0692\",\"thickness\":\"141.229[um]\"},\"tag"
            "\":\"d2\",\"type\":\"rf_dielectric\"},{\"label\":\"M3\",\"properties\":{\"model\":\"faces\",\"sigma\":\"3.40668e+06\","
            "\"thickness\":\"2.93341[um]\"},\"tag\":\"m3\",\"type\":\"rf_metal\"},{\"label\":\"D3\",\"properties\":{\"epsr\":\"6.41"
            "61\",\"thickness\":\"141.12[um]\"},\"tag\":\"d3\",\"type\":\"rf_dielectric\"},{\"label\":\"M4\",\"properties\":{\"mode"
            "l\":\"sheet\",\"sigma\":\"4.35603e+06\",\"thickness\":\"6.16939[um]\"},\"tag\":\"m4\",\"type\":\"rf_metal\"}],\"label\""
            ":\"Stack\",\"tag\":\"stack\",\"type\":\"rf_stack\"},{\"children\":[{\"label\":\"Processing\",\"tag\":\"proc\",\"type\""
            ":\"rf_processing\"},{\"children\":[{\"label\":\"shape\",\"properties\":{\"layer\":\"M2\",\"points\":[[\"-206.165[um]\""
            ",\"10.9331[um]\"],[\"-249.84[um]\",\"54.6081[um]\"],[\"-7.84208[um]\",\"-197.868[um]\"],[\"-7.84208[um]\",\"-420.03[um"
            "]\"],[\"136.215[um]\",\"-275.973[um]\"],[\"320.277[um]\",\"-460.035[um]\"]],\"shape\":\"polygon\"},\"tag\":\"s1\",\"ty"
            "pe\":\"rf_shape\"},{\"label\":\"shape\",\"properties\":{\"inner_radius\":\"11.8349[um]\",\"layer\":\"M4\",\"radius\":\""
            "11.882[um]\",\"shape\":\"ring\",\"x\":\"-233.567[um]\",\"y\":\"-111.023[um]\"},\"tag\":\"s2\",\"type\":\"rf_shape\"},{"
            "\"label\":\"shape\",\"properties\":{\"layer\":\"M1\",\"points\":[[\"169.932[um]\",\"-179.367[um]\"],[\"-10[um]\",\"-26"
            "0.186[um]\"],[\"-4.89868[um]\",\"-260.186[um]\"],[\"-371.599[um]\",\"289.832[um]\"],[\"-371.599[um]\",\"257.02[um]\"]]"
            ",\"shape\":\"polygon\"},\"tag\":\"s3\",\"type\":\"rf_shape\"},{\"label\":\"shape\",\"properties\":{\"anchor\":\"corner"
            "\",\"height\":\"277.127[um]\",\"layer\":\"M2\",\"shape\":\"rectangle\",\"width\":\"518.263[um]\",\"x\":\"169.988[um]\""
            ",\"y\":\"29.1751[um]\"},\"tag\":\"s4\",\"type\":\"rf_shape\"},{\"label\":\"ended\",\"properties\":{\"anchor\":\"corner"
            "\",\"height\":\"892.623[um]\",\"layer\":\"D3\",\"shape\":\"rectangle\",\"width\":\"304.075[um]\",\"x\":\"-214.265[um]\""
            ",\"y\":\"-22.5046[um]\"},\"tag\":\"e5\",\"type\":\"rf_shape\"}],\"label\":\"Shapes\",\"tag\":\"shapes\",\"type\":\"rf_"
            "shapes\"},{\"label\":\"Layer map\",\"tag\":\"layer_map\",\"type\":\"rf_layer_map\"},{\"label\":\"Cutout\",\"tag\":\"cu"
            "tout\",\"type\":\"rf_cutout\"}],\"label\":\"Layout\",\"properties\":{\"unit\":\"1[um]\"},\"tag\":\"layout\",\"type\":\""
            "rf_layout\"},{\"children\":[{\"label\":\"G\",\"properties\":{\"conductor\":\"M1\",\"x\":\"429.12[um]\",\"y\":\"167.739"
            "[um]\"},\"tag\":\"rt6\",\"type\":\"rf_return\"}],\"label\":\"Ports\",\"tag\":\"ports\",\"type\":\"rf_ports\"},{\"label"
            "\":\"Mesh\",\"properties\":{\"cells_across\":3,\"maximum\":\"156.923[um]\",\"most_cells\":168,\"most_panels\":2880,\"s"
            "tretch\":\"3.54198\"},\"tag\":\"mesh\",\"type\":\"rf_mesh\"},{\"label\":\"Study\",\"properties\":{\"from\":\"5.557e+09"
            "\",\"kind\":\"quasi_static\",\"points\":3,\"to\":\"1.018e+10\"},\"tag\":\"study\",\"type\":\"rf_study\"},{\"label\":\""
            "Results\",\"tag\":\"results\",\"type\":\"rf_results\"},{\"label\":\"Exports\",\"tag\":\"exports\",\"type\":\"rf_export"
            "s\"}],\"label\":\"Model\",\"properties\":{\"description\":\"fuzz\"},\"tag\":\"model\",\"type\":\"rf_model\"}}";
        // A bond wire with an end at y -1e308 µm.
        const QByteArray wire =
            model(QJsonArray{ground, m.node("rf_substrate", "sub", "SUB", {{"epsr", "4"}, {"thickness", "100[um]"}}),
                             m.node("rf_metal", "m1", "M1", {{"model", "sheet"}, {"sigma", "5e7"}, {"thickness", "1[um]"}})},
                  QJsonArray{m.node("rf_shape", "s1", "a", {{"layer", "M1"}, {"shape", "rectangle"}, {"x", "0"}, {"y", "0"}, {"width", "100[um]"}, {"height", "100[um]"}}),
                             m.node("rf_shape", "s2", "b", {{"layer", "M1"}, {"shape", "rectangle"}, {"x", "500[um]"}, {"y", "0"}, {"width", "100[um]"}, {"height", "100[um]"}}),
                             m.node("rf_bondwire", "w1", "w", {{"from_metal", "M1"}, {"x0", "50[um]"}, {"y0", "50[um]"}, {"to_metal", "M1"},
                                                              {"x1", "550[um]"}, {"y1", "-1e308[um]"}, {"height", "20[um]"}, {"diameter", "25[um]"},
                                                              {"profile", "ball"}})},
                  {{"cells_across", 2}, {"maximum", "50[um]"}}, {{"kind", "quasi_static"}, {"from", "1e9"}, {"to", "1e9"}});
        // Each as it should come to - refused, its reason said, or solved -,
        // under a watch: unbounded, each took the machine's memory before any
        // check here could fail.
        struct Case {
            const char* what;
            QByteArray json;
            const char* kind;
            const char* says;   ///< in a refused one's reason, or among the model's problems
        };
        // (The wire not read, its pads solved, and said among the model's
        //  problems - as before, a wire whose numbers are no numbers.)
        const QList<Case> cases{{"a bond wire's end at y -1e308 um", wire, "solved", "the bond wire w is not read"},
                                {"a metal 1e-300 m thick", thin, "solved", ""},
                                {"a metal 1e308 m thick", thick, "refused", "M1 is 1e+308 m thick: more than a metre"},
                                {"a metal -1e308 m thick", minus(sub, below, d2), "refused", "M1 is -1e+308 m thick: below nought"},
                                {"a substrate -1e308 m thick", minus(below, m1, d2), "refused", "SUB is -1e+308 m thick: below nought"},
                                {"a dielectric -1e308 m thick", minus(sub, m1, below), "refused", "D2 is -1e+308 m thick: below nought"},
                                {"a ring 0.05 um wide over an ended dielectric", fineRing, "refused", "more than the 2880 set up"},
                                {"eps_r 1e300", far(QStringLiteral("1e300"), QStringLiteral("3.5e8")), "refused", "relative permittivity above 1e12"},
                                {"eps_r 1e6 at 100 GHz", far(QStringLiteral("1e6"), QStringLiteral("1e11")), "refused", "would take"}};
        for (const Case& c : cases) {
            Outcome o;
            qucs_test::boundedRun(c.what, 30, 1500, [&] { o = run(c.json, 60); });
            const QString all = o.problem + QLatin1Char(' ') + o.said.join(QLatin1Char(' '));
            QVERIFY2(o.finding.isEmpty() && o.kind == QLatin1String(c.kind) && all.contains(QLatin1String(c.says)),
                     qPrintable(QStringLiteral("%1: %2 in %3 s %4 | %5").arg(QLatin1String(c.what), o.kind).arg(o.seconds).arg(o.finding, all)));
        }
    }

    // QUCS_FUZZ_FILE: that model file alone, solved as the cases are and
    // what it came to said - a case written by QUCS_FUZZ_DUMP or
    // QUCS_FUZZ_KEEP, run again.
    void aGivenFileIsSolvedOrRefused()
    {
        const QString path = qEnvironmentVariable("QUCS_FUZZ_FILE");
        if (path.isEmpty()) QSKIP("QUCS_FUZZ_FILE names no file");
        QFile f(path);
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(path));
        const Outcome o = run(f.readAll(), slowBuild() ? 90 : 30);
        fprintf(stderr, "rf25 fuzz file: %s in %.1f s%s\n", qPrintable(o.kind), o.seconds, qPrintable(o.finding.isEmpty() ? QString() : QStringLiteral(": ") + o.finding));
        QVERIFY2(o.finding.isEmpty(), qPrintable(o.finding));
    }

    // The stack files the model writes - HFSS's XML stackup, EMX's process
    // file - garbled and read back, and read into the model; lengths of
    // every sort read; an AEDT project's text and an edb.def garbled and
    // read: a stack or a reason, never a crash.
    void aGarbledStackFileIsReadOrRefused()
    {
        const quint64 first = qEnvironmentVariableIsSet("QUCS_FUZZ_SEED") ? qEnvironmentVariable("QUCS_FUZZ_SEED").toULongLong() : 20261130;
        const double seconds = qEnvironmentVariableIntValue("QUCS_FUZZ_SECONDS");
        const int cases = qEnvironmentVariableIsSet("QUCS_FUZZ_CASES") ? qEnvironmentVariableIntValue("QUCS_FUZZ_CASES") : 200;
        QElapsedTimer t;
        t.start();
        int n = 0, read = 0;
        for (quint64 seed = first;; ++seed, ++n) {
            if (seconds > 0 ? t.elapsed() >= seconds * 1000 : n >= cases) break;
            fprintf(stderr, "rf25 fuzz stack seed %llu\n", static_cast<unsigned long long>(seed));
            fflush(stderr);
            Maker maker(seed);
            const std::optional<rf::Model> model = rf::Model::fromJson(QJsonDocument(maker.model()).toJson(QJsonDocument::Compact));
            if (!model) continue;
            std::mt19937_64 g(seed * 104729 + 3);
            for (const bool hfss : {true, false}) {
                const rf::StackWritten w = hfss ? rf::hfssStackupOf(*model, QStringLiteral("fuzz")) : rf::emxProcessOf(*model, QStringLiteral("fuzz"));
                const QByteArray text = garbled(w.bytes(), g);
                QString why;
                const std::optional<rf::StackRead> r = hfss ? (g() % 2 ? rf::hfssStackupRead(text, QStringLiteral("fuzz.xml"), &why)
                                                                       : rf::stackTextRead(text, rf::StackFormat::Hfss, QStringLiteral("fuzz.xml"), &why))
                                                            : rf::stackTextRead(text, rf::StackFormat::Emx, QStringLiteral("fuzz.proc"), &why);
                if (!r) continue;
                ++read;
                QStringList notes;
                const rf::Model with = rf::withStackOf(*model, *r, &notes);
                Q_UNUSED(with.solveStack());
            }
            // Lengths: numbers, units, variables, operators, at random.
            {
                const QList<QString> tokens{QStringLiteral("1"), QStringLiteral("0.4"), QStringLiteral("1e-6"), QStringLiteral("mm"), QStringLiteral("um"),
                                            QStringLiteral("mil"), QStringLiteral("$w"), QStringLiteral("w"), QStringLiteral("+"), QStringLiteral("-"),
                                            QStringLiteral("*"), QStringLiteral("/"), QStringLiteral("("), QStringLiteral(")"), QStringLiteral("^"),
                                            QStringLiteral(" "), QStringLiteral("1e400"), QStringLiteral("nan"), QStringLiteral("sqrt("), QStringLiteral(",")};
                QString text;
                const int k = int(g() % 12);
                for (int i = 0; i < k; ++i) text += tokens.at(int(g() % tokens.size()));
                double metres = 0;
                QHash<QString, double> variables{{QStringLiteral("w"), 1e-4}, {QStringLiteral("$w"), 2e-4}};
                if (rf::lengthOf(text, variables, &metres)) QVERIFY2(!std::isnan(metres), qPrintable(text));
            }
            // An AEDT project's text, and an edb.def, garbled.
            {
                const QByteArray aedt = "$begin 'AnsoftProject'\n\t$begin 'Definitions'\n\t\t$begin 'Materials'\n\t\t\t$begin 'FR4'\n"
                                        "\t\t\t\tpermittivity='4.4'\n\t\t\t\tdielectric_loss_tangent='0.02'\n\t\t\t$end 'FR4'\n"
                                        "\t\t$end 'Materials'\n\t$end 'Definitions'\n\t$begin 'HFSS 3D Layout Design'\n\t\tName='D1'\n"
                                        "\t\t$begin 'Excitations'\n\t\t\t$begin 'Port1'\n\t\t\t\tType='Wave'\n\t\t\t$end 'Port1'\n"
                                        "\t\t$end 'Excitations'\n\t\t$begin 'Sweeps'\n\t\t\tRangeStart='1GHz'\n\t\t\tRangeEnd='10GHz'\n"
                                        "\t\t$end 'Sweeps'\n\t$end 'HFSS 3D Layout Design'\n$end 'AnsoftProject'\n";
                const rf::AedtProject p = rf::readAedt(QString::fromUtf8(garbled(aedt, g)));
                Q_UNUSED(p);
                const QByteArray edb = "$begin 'Hdr'\n\tVersion='10.6'\n\tLastUpdateTimeStamp=1\n\tEncrypted=false\n$end 'Hdr'\n"
                                       "$begin ''\n\tMode='Laminate'\n$end ''\n";
                rf::EdbDesign design;
                QString why;
                rf::readEdb(garbled(edb, g), {}, &design, &why);
            }
        }
        fprintf(stderr, "rf25 fuzz stacks: %d case(s) in %.0f s, %d read back\n", n, t.elapsed() / 1e3, read);
    }

    // Random models, drawn as a user might and now and then not: each
    // solved or refused with a reason, finite where solved, stopped when
    // asked.
    void aRandomModelIsSolvedOrRefused()
    {
        findings.clear();
        kinds.clear();
        const double seconds = qEnvironmentVariableIntValue("QUCS_FUZZ_SECONDS");
        const int cases = qEnvironmentVariableIsSet("QUCS_FUZZ_CASES") ? qEnvironmentVariableIntValue("QUCS_FUZZ_CASES") : (slowBuild() ? 6 : 24);
        fuzz(false, seconds > 0 ? 0 : cases, seconds);
        QVERIFY2(findings.isEmpty(), qPrintable(findings.join(QLatin1Char('\n'))));
    }

    // Those models' files mutated - properties made words, empty, past
    // every bound, another type; nodes dropped or doubled; the bytes cut -
    // through the loader and the solve.
    void aMutatedModelIsReadOrRefused()
    {
        findings.clear();
        kinds.clear();
        const double seconds = qEnvironmentVariableIntValue("QUCS_FUZZ_SECONDS");
        const int cases = qEnvironmentVariableIsSet("QUCS_FUZZ_CASES") ? qEnvironmentVariableIntValue("QUCS_FUZZ_CASES") : (slowBuild() ? 10 : 40);
        fuzz(true, seconds > 0 ? 0 : cases, seconds);
        QVERIFY2(findings.isEmpty(), qPrintable(findings.join(QLatin1Char('\n'))));
    }
};

QTEST_MAIN(TestRf25Fuzz)
#include "test_rf25_fuzz.moc"

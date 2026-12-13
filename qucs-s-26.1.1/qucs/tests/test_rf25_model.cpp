/*
 * An RF 2.5D model (rf25/rf25_model.h): the tree and its
 * kinds, the file it is written to and read from, the stack read out of it
 * in SI, and everything the stack and the model say is wrong with them.
 * There is no solver yet, and nothing here asks for one.
 */
#include <QtTest>
#include <QJsonObject>
#include <QJsonDocument>
#include <QJsonArray>

#include "rf25/rf25_model.h"
#include "rf25/rf25_green.h"

#include <tuple>

namespace rf = qucs_s::rf25;

namespace {

/// A node of \a type under \a parent, with a tag and a label.
rf::Node& add(rf::Node& parent, const char* type, const QString& tag, const QString& label = {})
{
    rf::Node n;
    n.type = QLatin1String(type);
    n.tag = tag;
    n.label = label;
    parent.children.push_back(n);
    return parent.children.back();
}

void set(rf::Node& node, const char* key, const QString& value)
{
    node.props.insert(QLatin1String(key), value);
}

/// A stack of a substrate, an oxide and two metals with a via between them -
/// the shape of a real one, and the base for the checks below.
rf::Model twoMetals()
{
    rf::Model m;
    for (const char* type : {"rf_parameters", "rf_stack", "rf_layout", "rf_ports", "rf_mesh", "rf_study"})
        add(m.root, type, QString());
    rf::Node& stack = m.stackNode();
    rf::Node& substrate = add(stack, "rf_substrate", QStringLiteral("sub1"), QStringLiteral("Si"));
    set(substrate, "thickness", QStringLiteral("300[um]"));
    set(substrate, "epsr", QStringLiteral("11.9"));
    set(substrate, "sigma", QStringLiteral("10"));
    rf::Node& ild = add(stack, "rf_dielectric", QStringLiteral("d1"), QStringLiteral("ILD1"));
    set(ild, "thickness", QStringLiteral("1[um]"));
    set(ild, "epsr", QStringLiteral("4.1"));
    rf::Node& m1 = add(stack, "rf_metal", QStringLiteral("m1"), QStringLiteral("M1"));
    set(m1, "thickness", QStringLiteral("0.6[um]"));
    set(m1, "sigma", QStringLiteral("3.3e7"));
    rf::Node& ild2 = add(stack, "rf_dielectric", QStringLiteral("d2"), QStringLiteral("ILD2"));
    set(ild2, "thickness", QStringLiteral("2[um]"));
    set(ild2, "epsr", QStringLiteral("4.1"));
    rf::Node& via = add(stack, "rf_via", QStringLiteral("v1"), QStringLiteral("V1"));
    set(via, "from", QStringLiteral("M1"));
    set(via, "to", QStringLiteral("M2"));
    set(via, "sigma", QStringLiteral("2.1e7"));
    rf::Node& m2 = add(stack, "rf_metal", QStringLiteral("m2"), QStringLiteral("M2"));
    set(m2, "thickness", QStringLiteral("0.9[um]"));
    set(m2, "sigma", QStringLiteral("3.3e7"));
    return m;
}

bool says(const QStringList& problems, const char* words)
{
    for (const QString& p : problems)
        if (p.contains(QLatin1String(words), Qt::CaseInsensitive)) return true;
    return false;
}

} // namespace

class TestRf25Model : public QObject
{
    Q_OBJECT

private slots:
    // Every kind of the tree is in the table, each with its own type, and
    // the multiphysics table has none of them (nor this one any of its).
    void theKindsAreItsOwn()
    {
        const QList<const rf::NodeKind*> kinds = rf::nodeKinds();
        QVERIFY2(kinds.size() >= 18, qPrintable(QString::number(kinds.size())));
        QSet<QString> types;
        for (const rf::NodeKind* k : kinds) {
            QVERIFY2(k->type.startsWith(QLatin1String("rf_")), qPrintable(k->type));
            QVERIFY2(!types.contains(k->type), qPrintable(k->type));
            types.insert(k->type);
            QVERIFY2(!k->title.isEmpty(), qPrintable(k->type));
            // Every child it offers is a kind of this table.
            for (const QString& child : k->children)
                QVERIFY2(rf::nodeKind(child) != nullptr, qPrintable(k->type + QStringLiteral(" -> ") + child));
            // Every property has a key and a label.
            for (const rf::PropertyDef& p : k->properties) {
                QVERIFY2(!p.key.isEmpty(), qPrintable(k->type));
                QVERIFY2(!p.label.isEmpty(), qPrintable(k->type + QStringLiteral(".") + p.key));
            }
        }
        // The two tables do not reach into each other.
        QVERIFY(rf::nodeKind(QStringLiteral("rectangle")) == nullptr);
        QVERIFY(qucs_s::fem::nodeKind(QStringLiteral("rf_metal")) == nullptr);
        QVERIFY(rf::nodeKind(QStringLiteral("rf_metal")) != nullptr);
    }

    // A new model has the parts of the tree and a stack one can look at,
    // and it goes to JSON and back as it was.
    void aBlankModelIsWrittenAndRead()
    {
        const rf::Model blank = rf::Model::blank();
        for (const char* type : {"rf_parameters", "rf_stack", "rf_layout", "rf_ports", "rf_mesh", "rf_study",
                                 "rf_results", "rf_exports"})
            QVERIFY2(blank.root.child(QLatin1String(type)) != nullptr, type);
        QVERIFY(blank.layout().child(QStringLiteral("rf_layer_map")) != nullptr);
        QVERIFY(blank.layout().child(QStringLiteral("rf_processing")) != nullptr);
        // A ground, a substrate, an oxide and a metal: solved, a line with
        // something to return through (a phase B check
        // found the starter's first solve a strip with no ground).
        QCOMPARE(blank.stackNode().children.size(), std::size_t(4));
        QCOMPARE(blank.stackNode().children.front().type, QStringLiteral("rf_ground"));
        QVERIFY2(blank.stack().ok(), qPrintable(blank.stack().problems.join(" | ")));
        QCOMPARE(blank.stack().layers.first().kind, rf::Layer::Ground);

        const QByteArray json = blank.toJson();
        QVERIFY2(json.contains("\"qucs-s rf 2.5d 1\""), json.left(120).constData());
        QString why;
        const std::optional<rf::Model> back = rf::Model::fromJson(json, &why);
        QVERIFY2(back.has_value(), qPrintable(why));
        QCOMPARE(back->toJson(), json);

        // What is not an RF 2.5D model is refused, and says why.
        QVERIFY(!rf::Model::fromJson(QByteArray("{"), &why).has_value());
        QVERIFY2(why.contains(QLatin1String("JSON")), qPrintable(why));
        // An array: JSON, but no object - said as "no error occurred".
        QVERIFY(!rf::Model::fromJson(QByteArray("[1, 2]"), &why).has_value());
        QVERIFY2(why.contains(QLatin1String("It is JSON, but not an object")), qPrintable(why));
        QVERIFY(!rf::Model::fromJson(QByteArray("{\"format\": \"qucs-s multiphysics 1\"}"), &why).has_value());
        QVERIFY2(why.contains(QLatin1String("rf 2.5d")), qPrintable(why));
        QVERIFY(!rf::Model::fromJson(QByteArray("{\"format\": \"qucs-s rf 2.5d 1\", \"tree\": {\"type\": \"model\"}}"), &why)
                     .has_value());
        QVERIFY2(why.contains(QLatin1String("not rooted")), qPrintable(why));
    }

    // Every node can be found by tag: the parts of the tree itself are
    // named by their kind ("stack", "layer_map"), a file written before
    // they were gets them on read, and a tag two nodes share - a file
    // written by hand, or two stacks copied together - is made its own,
    // since find() would otherwise answer with the wrong node.
    void everyNodeHasATagOfItsOwn()
    {
        const rf::Model blank = rf::Model::blank();
        QCOMPARE(blank.root.tag, QStringLiteral("model"));
        QCOMPARE(blank.stackNode().tag, QStringLiteral("stack"));
        QCOMPARE(blank.layout().tag, QStringLiteral("layout"));
        QCOMPARE(blank.layout().child(QStringLiteral("rf_layer_map"))->tag, QStringLiteral("layer_map"));
        QVERIFY(blank.find(QStringLiteral("stack")) != nullptr);

        // Two metals of one tag, as a hand-written file may have them.
        const QByteArray json =
            "{\"format\": \"qucs-s rf 2.5d 1\", \"tree\": {\"type\": \"rf_model\", \"children\": ["
            "{\"type\": \"rf_stack\", \"children\": ["
            "{\"type\": \"rf_metal\", \"tag\": \"m1\", \"label\": \"M1\"},"
            "{\"type\": \"rf_metal\", \"tag\": \"m1\", \"label\": \"M2\"}]}]}}";
        QString why;
        const std::optional<rf::Model> m = rf::Model::fromJson(json, &why);
        QVERIFY2(m.has_value(), qPrintable(why));
        QCOMPARE(m->stackNode().children.size(), std::size_t(2));
        const QString first = m->stackNode().children[0].tag, second = m->stackNode().children[1].tag;
        QCOMPARE(first, QStringLiteral("m1"));
        QVERIFY2(second != first, qPrintable(second));
        QVERIFY(!second.isEmpty());
        QCOMPARE(m->find(first)->label, QStringLiteral("M1"));
        QCOMPARE(m->find(second)->label, QStringLiteral("M2"));

        // Nodes with no tag at all, as a script writes them: each one of
        // its own, and an empty tag finds none. (rf25_edit's "p1", found by
        // its label, was looked up by its empty tag and set the ground, the
        // first node without one.)
        const QByteArray bare =
            "{\"format\": \"qucs-s rf 2.5d 1\", \"tree\": {\"type\": \"rf_model\", \"children\": ["
            "{\"type\": \"rf_stack\", \"children\": ["
            "{\"type\": \"rf_ground\", \"label\": \"g1\"}, {\"type\": \"rf_substrate\", \"label\": \"d1\"},"
            "{\"type\": \"rf_metal\", \"label\": \"t1\"}, {\"type\": \"rf_dielectric\", \"label\": \"ild\"},"
            "{\"type\": \"rf_metal\", \"label\": \"poly\"}, {\"type\": \"rf_metal\", \"label\": \"m1\"}]},"
            "{\"type\": \"rf_ports\", \"children\": ["
            "{\"type\": \"rf_edge_port\", \"label\": \"p1\"}, {\"type\": \"rf_edge_port\", \"label\": \"p2\"},"
            "{\"type\": \"rf_terminal\", \"label\": \"tip\"}]}]}}";
        const std::optional<rf::Model> b = rf::Model::fromJson(bare, &why);
        QVERIFY2(b.has_value(), qPrintable(why));
        QSet<QString> tags;
        int nodes = 0;
        std::function<void(const rf::Node&)> walk = [&](const rf::Node& n) {
            ++nodes;
            QVERIFY2(!n.tag.isEmpty(), qPrintable(n.type));
            tags.insert(n.tag);
            QCOMPARE(b->find(n.tag), &n);
            for (const rf::Node& c : n.children) walk(c);
        };
        walk(b->root);
        QCOMPARE(int(tags.size()), nodes);
        QVERIFY(b->find(QString()) == nullptr);
        // And no tag made is another node's label: a layer is found by its
        // label or its tag, and poly made "m1" took the strips drawn on the
        // metal labelled m1 (a terminal made "t1", the oxide "d1", alike).
        QSet<QString> labels;
        std::function<void(const rf::Node&)> named = [&](const rf::Node& n) {
            if (!n.label.isEmpty()) labels.insert(n.label);
            for (const rf::Node& c : n.children) named(c);
        };
        named(b->root);
        std::function<void(const rf::Node&)> apart = [&](const rf::Node& n) {
            QVERIFY2(!labels.contains(n.tag) || n.tag == n.label, qPrintable(QStringLiteral("%1 tagged %2").arg(n.label, n.tag)));
            for (const rf::Node& c : n.children) apart(c);
        };
        apart(b->root);
        const rf::Stack st = b->stack();
        const rf::Layer* m1 = st.named(QStringLiteral("m1"));
        QVERIFY2(m1 != nullptr && m1->name == QLatin1String("m1"), m1 != nullptr ? qPrintable(m1->name) : "none");
        // A file that tags some nodes and not others: the tag made for an
        // untagged metal is none the file gives, wherever that node stands.
        const QByteArray partly =
            "{\"format\": \"qucs-s rf 2.5d 1\", \"tree\": {\"type\": \"rf_model\", \"children\": ["
            "{\"type\": \"rf_stack\", \"children\": ["
            "{\"type\": \"rf_metal\", \"label\": \"low\"}, {\"type\": \"rf_metal\", \"label\": \"mid\"},"
            "{\"type\": \"rf_metal\", \"tag\": \"m1\", \"label\": \"top\"},"
            "{\"type\": \"rf_metal\", \"tag\": \"m2\", \"label\": \"cap\"}]}]}}";
        const std::optional<rf::Model> p = rf::Model::fromJson(partly, &why);
        QVERIFY2(p.has_value(), qPrintable(why));
        QCOMPARE(p->find(QStringLiteral("m1"))->label, QStringLiteral("top"));
        QCOMPARE(p->find(QStringLiteral("m2"))->label, QStringLiteral("cap"));
        QSet<QString> metals;
        for (const rf::Node& n : p->stackNode().children) {
            QVERIFY2(!n.tag.isEmpty() && !metals.contains(n.tag), qPrintable(QStringLiteral("%1 tagged %2").arg(n.label, n.tag)));
            metals.insert(n.tag);
            QCOMPARE(p->find(n.tag), &n);
        }
        // A node made in the model, or added to it, is tagged apart from
        // the labels too.
        rf::Model made = *b;
        const QString tag = made.newTag(QStringLiteral("m"));
        QVERIFY2(!labels.contains(tag), qPrintable(tag));
        // (The node added labelled with the first tag free, the one its own
        //  tag would otherwise be.)
        rf::Node metal;
        metal.type = QStringLiteral("rf_metal");
        metal.label = tag;
        rf::Node* added = made.add(QStringLiteral("stack"), metal);
        QVERIFY(added != nullptr);
        QVERIFY2(!labels.contains(added->tag) && added->tag != tag, qPrintable(added->tag));
    }

    // Nodes made one by one and tagged together (a stack file's layers read
    // in) are tagged clear of the rest of the model's labels too: a port
    // labelled with the tag the first metal would take.
    void nodesTaggedApartAreClearOfTheRestsLabels()
    {
        rf::Model m = rf::Model::blank();
        m.stackNode().children.clear();
        const QString first = m.make(QStringLiteral("rf_metal")).tag;
        rf::Node port = m.make(QStringLiteral("rf_internal_port"));
        port.label = first;
        m.ports().children.push_back(port);
        QList<rf::Node> made;
        for (const QString& label : {QStringLiteral("top"), QStringLiteral("low")}) {
            rf::Node n = m.make(QStringLiteral("rf_metal"));
            n.label = label;
            made << n;
        }
        rf::tagApart(made, &m);
        for (const rf::Node& n : std::as_const(made)) QVERIFY2(n.tag != first, qPrintable(n.label + QStringLiteral(" tagged ") + n.tag));
        QVERIFY(made.at(0).tag != made.at(1).tag);

        // And labelled after they were made, in the model: each one whose tag
        // is another's label gets one of its own; one whose tag is its own
        // label keeps it, and so does a part of the tree.
        rf::Model k = rf::Model::blank();
        k.stackNode().children.clear();
        rf::Node a = k.make(QStringLiteral("rf_metal")), b = k.make(QStringLiteral("rf_metal"));
        a.tag = QStringLiteral("x1");
        a.label = QStringLiteral("x2");
        b.tag = QStringLiteral("x2");
        b.label = QStringLiteral("x2b");
        rf::Node own = k.make(QStringLiteral("rf_metal"));
        own.tag = own.label = QStringLiteral("x3");
        rf::Node stackLabelled = k.make(QStringLiteral("rf_metal"));
        stackLabelled.label = QStringLiteral("stack");
        k.stackNode().children = {a, b, own, stackLabelled};
        // (The tag given clear of the labels too: three oxides labelled
        //  with the first three a metal would take.)
        const QString prefix = k.make(QStringLiteral("rf_metal")).tag.chopped(1);
        QStringList taken;
        for (int i = 1; i <= 3; ++i) {
            rf::Node oxide = k.make(QStringLiteral("rf_dielectric"));
            oxide.tag = QStringLiteral("y%1").arg(i);
            oxide.label = prefix + QString::number(i);
            taken << oxide.label;
            k.stackNode().children.push_back(oxide);
        }
        k.tagClearOfLabels();
        QCOMPARE(k.stackNode().children[0].tag, QStringLiteral("x1"));
        QVERIFY2(k.stackNode().children[1].tag != QStringLiteral("x2"), qPrintable(k.stackNode().children[1].tag));
        QVERIFY2(!taken.contains(k.stackNode().children[1].tag), qPrintable(k.stackNode().children[1].tag));
        QCOMPARE(k.stackNode().children[2].tag, QStringLiteral("x3"));
        QCOMPARE(k.stackNode().tag, QStringLiteral("stack"));
        QVERIFY(k.find(QStringLiteral("x2")) == nullptr);
    }

    // A node made is named one past the highest of its stem in use, by any
    // node: an internal port made beside edge ports P1 and P2 is P3 - it was
    // counted among internal ports alone, and came out a second P1 (found
    // once ports were drawn on the layout); after a gap, past the highest.
    void aNewNodeIsNamedPastTheHighestOfItsStem()
    {
        rf::Model m = rf::Model::blank();
        for (const char* type : {"rf_edge_port", "rf_edge_port"}) {
            rf::Node port = m.make(QLatin1String(type));
            QVERIFY(m.add(QStringLiteral("ports"), port) != nullptr);
        }
        QCOMPARE(m.ports().children.back().label, QStringLiteral("P2"));
        QCOMPARE(m.make(QStringLiteral("rf_internal_port")).label, QStringLiteral("P3"));
        m.ports().children.front().label = QStringLiteral("P7");
        QCOMPARE(m.make(QStringLiteral("rf_edge_port")).label, QStringLiteral("P8"));
        QCOMPARE(m.make(QStringLiteral("rf_metal")).label, QStringLiteral("M2"));
    }

    // The stack read out: SI throughout, the layers placed from the bottom
    // up, a via taking no room of its own, and the parameters usable in
    // any of it.
    void theStackIsReadInSi()
    {
        rf::Model m = twoMetals();
        QJsonArray parameters;   // (one row: by append, never a braced copy)
        parameters.append(QJsonArray{QStringLiteral("t_top"), QStringLiteral("0.9[um]")});
        QCOMPARE(parameters.size(), 1);
        QVERIFY(parameters.first().isArray());
        m.root.child(QStringLiteral("rf_parameters"))->props.insert(QStringLiteral("rows"), parameters);
        m.stackNode().children.back().props.insert(QStringLiteral("thickness"), QStringLiteral("t_top"));

        const rf::Stack s = m.stack();
        QVERIFY2(s.problems.isEmpty(), qPrintable(s.problems.join(QStringLiteral(" | "))));
        QCOMPARE(s.layers.size(), 6);
        QCOMPARE(s.layers.at(0).kind, rf::Layer::Substrate);
        QCOMPARE(s.layers.at(0).thickness, 300e-6);
        QCOMPARE(s.layers.at(0).epsr, 11.9);
        QCOMPARE(s.layers.at(0).sigma, 10.0);
        QCOMPARE(s.layers.at(2).name, QStringLiteral("M1"));
        QCOMPARE(s.layers.at(2).thickness, 0.6e-6);
        // The parameter reached the top metal.
        QCOMPARE(s.layers.at(5).thickness, 0.9e-6);
        // From the bottom up, each on the one below it.
        QCOMPARE(s.layers.at(0).z0, 0.0);
        QCOMPARE(s.layers.at(1).z0, 300e-6);
        QCOMPARE(s.layers.at(2).z0, 301e-6);
        QCOMPARE(s.layers.at(2).z1, 301.6e-6);
        // The via sits where the dielectric it goes through is, and adds
        // nothing to the height.
        QCOMPARE(s.layers.at(4).kind, rf::Layer::Via);
        QCOMPARE(s.layers.at(4).z0, s.layers.at(4).z1);
        QCOMPARE(s.height(), s.layers.at(5).z1);
        QCOMPARE(s.conductors(), (QStringList{QStringLiteral("M1"), QStringLiteral("M2")}));
        QVERIFY(s.named(QStringLiteral("M2")) != nullptr);
        QVERIFY(s.named(QStringLiteral("M3")) == nullptr);
        QVERIFY(s.named(QStringLiteral("m1")) != nullptr);   // (by its tag too)

        // A layer switched off is not in the stack at all.
        m.stackNode().children.at(3).enabled = false;
        QCOMPARE(m.stack().layers.size(), 5);
    }

    // A dielectric's dispersion is read with the frequency it is given at, and
    // a stack taken at a frequency is Djordjevic-Sarkar's values there and
    // dispersive no more; a file that says nothing of it is the same at
    // every frequency, as it was.
    void aDielectricsDispersionIsReadAndTakenAtAFrequency()
    {
        rf::Model m = twoMetals();
        QVERIFY(!m.stack().dispersive());
        rf::Node& sub = m.stackNode().children.front();
        sub.props.insert(QStringLiteral("tand"), QStringLiteral("0.02"));
        sub.props.insert(QStringLiteral("dispersion"), QStringLiteral("djordjevic_sarkar"));
        sub.props.insert(QStringLiteral("dispersion_at"), QStringLiteral("2[GHz]"));
        const rf::Stack s = m.stack();
        QVERIFY2(s.ok(), qPrintable(s.problems.join(" | ")));
        QVERIFY(s.dispersive());
        QCOMPARE(s.layers.at(0).dispersion, QStringLiteral("djordjevic_sarkar"));
        QCOMPARE(s.layers.at(0).dispersionAt, 2e9);
        const rf::Stack at = s.atFrequency(20e9);
        QVERIFY(!at.dispersive());
        const std::complex<double> e = rf::djordjevicSarkar(11.9, 0.02, 2e9, 20e9);
        QCOMPARE(at.layers.at(0).epsr, e.real());
        QCOMPARE(at.layers.at(0).tand, -e.imag() / e.real());
        QCOMPARE(at.layers.at(1).epsr, s.layers.at(1).epsr);   // (not dispersive: as it was)
        // A uniaxial layer's eps_z taken by its susceptibility, the plane's
        // share: one given at 1.01 stays over 1 (it was scaled with eps itself,
        // to 0.96 at 40 GHz, which the solve then refused - the review of
        // 3f31f0c4); one the same as the plane's is the plane's.
        {
            rf::Stack u = s;
            u.layers[0].epsz = 1.01;
            const rf::Stack at40 = u.atFrequency(40e9);
            const double e40 = rf::djordjevicSarkar(11.9, 0.02, 2e9, 40e9).real();
            QVERIFY2(at40.layers.at(0).epsz > 1, qPrintable(QString::number(at40.layers.at(0).epsz)));
            QVERIFY(std::abs(at40.layers.at(0).epsz - (1 + 0.01 * (e40 - 1) / 10.9)) < 1e-12);
            // The full wave's the same, its real part (the review of
            // 27cc932c: it scaled eps_z itself, 0.29 % from the quasi-static's
            // and under 1 for this one), with the plane's loss tangent.
            u.layers[0].epsz = 1.01;
            {
                const rf::Layers slabs = rf::layersOf(u);
                QVERIFY2(slabs.problems.isEmpty(), qPrintable(slabs.problems.join(" | ")));
                const std::complex<double> z = slabs.slabs.at(0).permittivityZAt(40e9);
                const std::complex<double> plane = slabs.slabs.at(0).permittivityAt(40e9);
                QVERIFY2(std::abs(z.real() - at40.layers.at(0).epsz) < 1e-12, qPrintable(QStringLiteral("%1 against %2").arg(z.real()).arg(at40.layers.at(0).epsz)));
                QVERIFY(std::abs(z.imag() / z.real() - plane.imag() / plane.real()) < 1e-12);
            }
            // Not dispersive: eps_z (1 - j tan d), as it was.
            {
                rf::Stack plain = u;
                plain.layers[0].dispersion.clear();
                plain.layers[0].epsz = 13;
                const std::complex<double> z = rf::layersOf(plain).slabs.at(0).permittivityZAt(40e9);
                QVERIFY(std::abs(z - std::complex<double>(13, -13 * 0.02)) < 1e-12);
            }
            u.layers[0].epsz = 11.9;
            QVERIFY(std::abs(u.atFrequency(40e9).layers.at(0).epsz - e40) < 1e-12);
        }
        // Written and read back.
        const std::optional<rf::Model> back = rf::Model::fromJson(m.toJson());
        QVERIFY(back.has_value());
        QCOMPARE(back->stack().layers.at(0).dispersionAt, 2e9);
        // A substrate's permeability and its loss, read and kept round a file;
        // none said is not magnetic; nought or less said.
        QVERIFY(!m.stack().magnetic());
        sub.props.insert(QStringLiteral("mur"), QStringLiteral("3"));
        sub.props.insert(QStringLiteral("mtand"), QStringLiteral("0.01"));
        {
            const rf::Stack ms = rf::Model::fromJson(m.toJson())->stack();
            QVERIFY(ms.magnetic());
            QCOMPARE(ms.layers.at(0).mur, 3.0);
            QCOMPARE(ms.layers.at(0).mtand, 0.01);
        }
        sub.props.insert(QStringLiteral("mur"), QStringLiteral("0"));
        QVERIFY2(m.stack().problems.join(' ').contains(QStringLiteral("relative permeability of no more than nought")),
                 qPrintable(m.stack().problems.join(" | ")));
        sub.props.insert(QStringLiteral("mur"), QStringLiteral("1"));
        sub.props.insert(QStringLiteral("mtand"), QStringLiteral("0"));
        // Uniaxial, read and kept round a file; in-plane anisotropy taken as
        // the geometric mean, its two kept for the note; below 1 said.
        sub.props.insert(QStringLiteral("epsz"), QStringLiteral("14"));
        sub.props.insert(QStringLiteral("epsy"), QStringLiteral("10"));
        {
            const rf::Stack us = rf::Model::fromJson(m.toJson())->stack();
            QVERIFY2(us.ok(), qPrintable(us.problems.join(" | ")));
            QCOMPARE(us.layers.at(0).epsz, 14.0);
            QVERIFY(us.layers.at(0).averaged());
            QCOMPARE(us.layers.at(0).epsx, 11.9);
            QCOMPARE(us.layers.at(0).epsy, 10.0);
            QCOMPARE(us.layers.at(0).epsr, std::sqrt(11.9 * 10.0));
        }
        sub.props.insert(QStringLiteral("epsz"), QStringLiteral("0.5"));
        QVERIFY2(m.stack().problems.join(' ').contains(QStringLiteral("along z or y below 1")), qPrintable(m.stack().problems.join(" | ")));
        // And along y, as given - 0.5 averaged with 4 passed as 1.41 (the
        // review of f72ac35b); below nought too.
        sub.props.insert(QStringLiteral("epsz"), QStringLiteral("0"));
        for (const char* y : {"0.5", "-2"}) {
            sub.props.insert(QStringLiteral("epsy"), QLatin1String(y));
            QVERIFY2(m.stack().problems.join(' ').contains(QStringLiteral("along z or y below 1")), qPrintable(y + m.stack().problems.join(" | ")));
        }
        sub.props.insert(QStringLiteral("epsy"), QStringLiteral("10"));
        QVERIFY(m.stack().ok());
        sub.props.insert(QStringLiteral("epsz"), QStringLiteral("0"));
        sub.props.insert(QStringLiteral("epsy"), QStringLiteral("0"));
        QVERIFY(!m.stack().layers.at(0).averaged() && m.stack().layers.at(0).epsz == 0);
        // A metal's roughness by Huray's model, read with its nodules and
        // their surface ratio, and kept round a file.
        for (rf::Node& c : m.stackNode().children)
            if (c.type == QLatin1String("rf_metal")) {
                c.props.insert(QStringLiteral("roughness_model"), QStringLiteral("huray"));
                c.props.insert(QStringLiteral("nodule_radius"), QStringLiteral("0.4[um]"));
                c.props.insert(QStringLiteral("surface_ratio"), QStringLiteral("2.5"));
                break;
            }
        const rf::Layer* rough = nullptr;
        const rf::Stack withHuray = rf::Model::fromJson(m.toJson())->stack();
        for (const rf::Layer& l : withHuray.layers)
            if (l.kind == rf::Layer::Metal) {
                rough = &l;
                break;
            }
        QVERIFY(rough != nullptr && rough->huray);
        QCOMPARE(rough->nodule, 0.4e-6);
        QCOMPARE(rough->surfaceRatio, 2.5);
        // Its frequency nought or less is said.
        sub.props.insert(QStringLiteral("dispersion_at"), QStringLiteral("0"));
        QVERIFY2(m.stack().problems.join(' ').contains(QStringLiteral("given at no frequency")), qPrintable(m.stack().problems.join(" | ")));
        // And what would fit no material (the review of 3789cfcb, each
        // computed there independently): given outside the model's poles, 1
        // kHz to 1 THz - 11.9 and 0.02 at 10 Hz made eps_inf -481, 4.3 and
        // 0.02 at 100 THz eps' 32 at 40 GHz -, or a loss so high that its
        // permittivity at a high frequency is under 1 - 4.3 and 0.2 at 1 MHz
        // made eps_inf -3.27, 4.3 and 0.1 there 0.52.
        for (const auto& [epsr, tand, at, says] :
             {std::tuple{"11.9", "0.02", "10", "outside Djordjevic-Sarkar's poles"},
              std::tuple{"4.3", "0.02", "100[THz]", "outside Djordjevic-Sarkar's poles"},
              std::tuple{"4.3", "0.2", "1[MHz]", "too high for Djordjevic-Sarkar's model"},
              std::tuple{"4.3", "0.1", "1[MHz]", "too high for Djordjevic-Sarkar's model"}}) {
            sub.props.insert(QStringLiteral("epsr"), QLatin1String(epsr));
            sub.props.insert(QStringLiteral("tand"), QLatin1String(tand));
            sub.props.insert(QStringLiteral("dispersion_at"), QLatin1String(at));
            const QString said = m.stack().problems.join(' ');
            QVERIFY2(said.contains(QLatin1String(says)), qPrintable(QStringLiteral("%1, %2 at %3: %4").arg(epsr, tand, at, said)));
        }
        // FR-4's and the substrate's own, at 1 GHz, are sound.
        for (const auto& [epsr, tand] : {std::pair{"4.3", "0.02"}, std::pair{"11.9", "0.02"}}) {
            sub.props.insert(QStringLiteral("epsr"), QLatin1String(epsr));
            sub.props.insert(QStringLiteral("tand"), QLatin1String(tand));
            sub.props.insert(QStringLiteral("dispersion_at"), QStringLiteral("1[GHz]"));
            QVERIFY2(m.stack().ok(), qPrintable(m.stack().problems.join(" | ")));
        }
    }

    // What the stack says cannot be: each check, one at a
    // time, on a stack that is otherwise sound.
    void aStackThatCannotBeSaysWhy()
    {
        {   // A thickness of nothing, and one that is no number at all.
            rf::Model m = twoMetals();
            m.stackNode().children.at(2).props.insert(QStringLiteral("thickness"), QStringLiteral("0"));
            QVERIFY2(says(m.stack().problems, "M1 has no thickness"), qPrintable(m.stack().problems.join(" | ")));
            m.stackNode().children.at(2).props.insert(QStringLiteral("thickness"), QStringLiteral("0.6[um"));
            QVERIFY2(says(m.stack().problems, "is not a number"), qPrintable(m.stack().problems.join(" | ")));
        }
        {   // Below nought, or past a metre: said as it is entered, in the
            // solve's own words - each of the substrate, a dielectric and a
            // metal, and the cover's height - not only when it is solved.
            for (const int at : {0, 1, 2}) {
                const char* who = at == 0 ? "Si" : at == 1 ? "ILD1" : "M1";
                rf::Model m = twoMetals();
                set(m.stackNode().children[at], "thickness", QStringLiteral("2"));
                QVERIFY2(says(m.stack().problems, (QByteArray(who) + " is 2 m thick: more than a metre").constData()),
                         qPrintable(m.stack().problems.join(" | ")));
                set(m.stackNode().children[at], "thickness", QStringLiteral("-1[um]"));
                QVERIFY2(says(m.stack().problems, (QByteArray(who) + " is -1e-06 m thick: below nought").constData())
                             && !says(m.stack().problems, "has no thickness"),
                         qPrintable(m.stack().problems.join(" | ")));
                set(m.stackNode().children[at], "thickness", QStringLiteral("1"));
                QVERIFY2(m.stack().ok(), qPrintable(m.stack().problems.join(" | ")));
            }
            rf::Model m = twoMetals();
            rf::Node& cover = add(m.stackNode(), "rf_cover", QStringLiteral("c1"), QStringLiteral("Lid"));
            set(cover, "height", QStringLiteral("1.5"));
            QVERIFY2(says(m.stack().problems, "The cover's height above the top is 1.5 m: more than a metre"),
                     qPrintable(m.stack().problems.join(" | ")));
            set(cover, "height", QStringLiteral("1[mm]"));
            QVERIFY2(m.stack().ok(), qPrintable(m.stack().problems.join(" | ")));
        }
        {   // A permittivity below 1 and a negative loss tangent.
            rf::Model m = twoMetals();
            m.stackNode().children.at(1).props.insert(QStringLiteral("epsr"), QStringLiteral("0.5"));
            m.stackNode().children.at(1).props.insert(QStringLiteral("tand"), QStringLiteral("-1"));
            QVERIFY(says(m.stack().problems, "permittivity below 1"));
            QVERIFY(says(m.stack().problems, "loss tangent below zero"));
            // And one past 1e12, no material's (its wavelength a hair, the
            // mesh's cells cut to it past any count).
            m.stackNode().children.at(1).props.insert(QStringLiteral("epsr"), QStringLiteral("1e300"));
            QVERIFY2(says(m.stack().problems, "permittivity above 1e12 (1e+300)"), qPrintable(m.stack().problems.join(" | ")));
            // Every one of them, as the solvers' check has them: along z or y
            // and beyond its shapes, each alone - and said as the one it is,
            // its own value (eps_z 2e12 was said with eps_r's "(1)").
            for (const auto& [key, words] : {std::pair{"epsz", "permittivity above 1e12 (2e+12 along z)"},
                                             std::pair{"epsy", "permittivity above 1e12 (2e+12 along y)"},
                                             std::pair{"beyond", "permittivity above 1e12 (2e+12 beyond its shapes)"}}) {
                rf::Model one = twoMetals();
                one.stackNode().children.at(1).props.insert(QLatin1String(key), QStringLiteral("2e12"));
                QVERIFY2(says(one.stack().problems, words), qPrintable(QLatin1String(key) + QStringLiteral(": ") + one.stack().problems.join(" | ")));
            }
        }
        {   // A metal and a via without conductivity.
            rf::Model m = twoMetals();
            m.stackNode().children.at(2).props.insert(QStringLiteral("sigma"), QStringLiteral("0"));
            m.stackNode().children.at(4).props.insert(QStringLiteral("sigma"), QStringLiteral("0"));
            QVERIFY(says(m.stack().problems, "M1 has no conductivity"));
            QVERIFY(says(m.stack().problems, "via V1 has no conductivity"));
            // Below nought, said as what it is - and a substrate's too, which
            // the solve refused and the edit did not list.
            m.stackNode().children.at(0).props.insert(QStringLiteral("sigma"), QStringLiteral("-1"));
            m.stackNode().children.at(2).props.insert(QStringLiteral("sigma"), QStringLiteral("-5.8e7"));
            m.stackNode().children.at(4).props.insert(QStringLiteral("sigma"), QStringLiteral("-1e7"));
            const QStringList p = m.stack().problems;
            QVERIFY2(says(p, "M1 has a conductivity below zero") && !says(p, "M1 has no conductivity"), qPrintable(p.join(" | ")));
            QVERIFY2(says(p, "via V1 has a conductivity below zero") && !says(p, "via V1 has no conductivity"), qPrintable(p.join(" | ")));
            QVERIFY2(p.join(' ').count(QStringLiteral("has a conductivity below zero")) == 3, qPrintable(p.join(" | ")));
        }
        {   // A ground plane's below nought too: of metal its conductivity, a
            // surface impedance its ohms a square. A perfect or open plane has
            // neither, whatever its node holds.
            for (const char* kind : {"metal", "impedance", "perfect", "open"}) {
                rf::Model m = twoMetals();
                rf::Node& g = add(m.stackNode(), "rf_ground", QStringLiteral("gnd"), QStringLiteral("GND"));
                set(g, "kind", QLatin1String(kind));
                set(g, "sigma", QStringLiteral("-5.8e7"));
                set(g, "impedance", QStringLiteral("-0.01"));
                const QStringList p = m.stack().problems;
                const QString k = QLatin1String(kind);
                QVERIFY2(says(p, "GND has a conductivity below zero") == (k == "metal"), qPrintable(k + ": " + p.join(" | ")));
                QVERIFY2(says(p, "GND has a surface impedance below zero") == (k == "impedance"), qPrintable(k + ": " + p.join(" | ")));
            }
        }
        {   // A via that names nothing, something that is no metal, and
            // two metals that are not neighbours.
            rf::Model m = twoMetals();
            m.stackNode().children.at(4).props.insert(QStringLiteral("to"), QString());
            QVERIFY(says(m.stack().problems, "does not say which metals"));
            m.stackNode().children.at(4).props.insert(QStringLiteral("to"), QStringLiteral("M7"));
            QVERIFY(says(m.stack().problems, "which is no metal"));

            rf::Model three = twoMetals();
            rf::Node& stack = three.stackNode();
            rf::Node& ild3 = add(stack, "rf_dielectric", QStringLiteral("d3"), QStringLiteral("ILD3"));
            set(ild3, "thickness", QStringLiteral("2[um]"));
            rf::Node& m3 = add(stack, "rf_metal", QStringLiteral("m3"), QStringLiteral("M3"));
            set(m3, "thickness", QStringLiteral("1[um]"));
            set(m3, "sigma", QStringLiteral("3.3e7"));
            QVERIFY(three.stack().problems.isEmpty());
            stack.children.at(4).props.insert(QStringLiteral("to"), QStringLiteral("M3"));
            QVERIFY2(says(three.stack().problems, "not neighbours"), qPrintable(three.stack().problems.join(" | ")));
        }
        {   // A via down to the ground: named "ground", or by the ground's own
            // name, from the lowest metal; not past a metal, not to itself.
            rf::Model m = twoMetals();
            rf::Node& stack = m.stackNode();
            add(stack, "rf_ground", QStringLiteral("gnd"), QStringLiteral("GND"));
            rf::Node& v0 = add(stack, "rf_via", QStringLiteral("v0"), QStringLiteral("V0"));
            set(v0, "from", QStringLiteral("ground"));
            set(v0, "to", QStringLiteral("M1"));
            set(v0, "sigma", QStringLiteral("5.8e7"));
            QVERIFY2(m.stack().problems.isEmpty(), qPrintable(m.stack().problems.join(" | ")));
            QVERIFY(m.stack().isGround(QStringLiteral("ground")) && m.stack().isGround(QStringLiteral("Ground")));
            QVERIFY(m.stack().isGround(QStringLiteral("GND")) && !m.stack().isGround(QStringLiteral("M1")));
            QVERIFY(!m.stack().isGround(QString()));
            stack.children.back().props.insert(QStringLiteral("from"), QStringLiteral("GND"));
            QVERIFY2(m.stack().problems.isEmpty(), qPrintable(m.stack().problems.join(" | ")));
            stack.children.back().props.insert(QStringLiteral("to"), QStringLiteral("M2"));
            QVERIFY2(says(m.stack().problems, "not neighbours"), qPrintable(m.stack().problems.join(" | ")));
            stack.children.back().props.insert(QStringLiteral("to"), QStringLiteral("ground"));
            QVERIFY2(says(m.stack().problems, "to itself"), qPrintable(m.stack().problems.join(" | ")));
            // With no ground in the stack the word names nothing.
            rf::Model bare = twoMetals();
            rf::Node& lone = add(bare.stackNode(), "rf_via", QStringLiteral("v0"), QStringLiteral("V0"));
            set(lone, "from", QStringLiteral("ground"));
            set(lone, "to", QStringLiteral("M1"));
            set(lone, "sigma", QStringLiteral("5.8e7"));
            QVERIFY2(says(bare.stack().problems, "which is no metal"), qPrintable(bare.stack().problems.join(" | ")));
            QVERIFY(!bare.stack().isGround(QStringLiteral("ground")));
        }
        {   // Two metals with nothing between them.
            rf::Model m = twoMetals();
            m.stackNode().children.erase(m.stackNode().children.begin() + 3);   // the oxide above M1
            QVERIFY2(says(m.stack().problems, "touch"), qPrintable(m.stack().problems.join(" | ")));
        }
        {   // A substrate that is not the first layer, and two of them.
            rf::Model m = twoMetals();
            rf::Node& second = add(m.stackNode(), "rf_substrate", QStringLiteral("sub2"), QStringLiteral("Si2"));
            set(second, "thickness", QStringLiteral("100[um]"));
            QVERIFY(says(m.stack().problems, "more than one substrate"));
            QVERIFY(says(m.stack().problems, "not the first layer"));
        }
        {   // A cover that is not last.
            rf::Model m = twoMetals();
            rf::Node& cover = add(m.stackNode(), "rf_cover", QStringLiteral("cov1"), QStringLiteral("Air"));
            set(cover, "height", QStringLiteral("1[mm]"));
            QVERIFY(m.stack().problems.isEmpty());
            std::swap(m.stackNode().children.at(5), m.stackNode().children.at(6));
            QVERIFY(says(m.stack().problems, "cover is not the last"));
        }
        {   // A stack with no metal at all.
            rf::Model m;
            add(m.root, "rf_stack", QString());
            rf::Node& only = add(m.stackNode(), "rf_dielectric", QStringLiteral("d1"), QStringLiteral("ILD"));
            set(only, "thickness", QStringLiteral("1[um]"));
            QVERIFY(says(m.stack().problems, "no metal"));
        }
    }

    // A new model's study sweeps adaptively - a few frequencies solved and
    // the rest from a rational fit -, written so; a file whose study says
    // nothing of it is read as it was saved, every point solved, and is not
    // given it on reading.
    void aNewStudyIsAdaptiveAndAFileThatSaysNothingIsNot()
    {
        const rf::Model blank = rf::Model::blank();
        const rf::Node* study = blank.root.child(QStringLiteral("rf_study"));
        QVERIFY(study != nullptr);
        QCOMPARE(study->props.value(QStringLiteral("adaptive")).toBool(), true);
        QVERIFY(blank.toJson().contains("\"adaptive\": true"));
        rf::Model old = blank;
        old.root.child(QStringLiteral("rf_study"))->props.remove(QStringLiteral("adaptive"));
        QString why;
        const std::optional<rf::Model> read = rf::Model::fromJson(old.toJson(), &why);
        QVERIFY2(read.has_value(), qPrintable(why));
        const rf::Node* readStudy = read->root.child(QStringLiteral("rf_study"));
        QVERIFY(readStudy != nullptr && !readStudy->props.contains(QStringLiteral("adaptive")));
        const rf::NodeKind* kind = rf::nodeKind(QStringLiteral("rf_study"));
        QVERIFY(kind != nullptr && kind->property(QStringLiteral("adaptive")) != nullptr);
        QCOMPARE(kind->property(QStringLiteral("adaptive"))->defaultValue.toBool(), false);
    }

    // A metal or impedance ground's loss in the full wave is asked for on
    // the ground ("Its loss in the full-wave solve"): read where the plane
    // can lose, and not where it is perfect or open, nor where not asked.
    void aGroundsLossInTheFullWaveIsReadWhereItCanLose()
    {
        const auto read = [](const QString& kind, bool asked) {
            rf::Model m = twoMetals();
            rf::Node ground;
            ground.type = QStringLiteral("rf_ground");
            ground.tag = QStringLiteral("gnd1");
            ground.label = QStringLiteral("GND");
            ground.props.insert(QStringLiteral("kind"), kind);
            ground.props.insert(QStringLiteral("sigma"), QStringLiteral("5.8e7"));
            ground.props.insert(QStringLiteral("impedance"), QStringLiteral("0.02"));
            if (asked) ground.props.insert(QStringLiteral("fullwave_loss"), true);
            m.stackNode().children.insert(m.stackNode().children.begin(), ground);
            const rf::Stack s = m.stack();
            const rf::Layer* g = s.named(QStringLiteral("GND"));
            return g != nullptr && s.ok() ? std::optional<rf::Layer>(*g) : std::nullopt;
        };
        const std::optional<rf::Layer> metal = read(QStringLiteral("metal"), true), impedance = read(QStringLiteral("impedance"), true);
        QVERIFY(metal && metal->lossInFullWave && metal->sigma == 5.8e7);
        QVERIFY(impedance && impedance->lossInFullWave && impedance->sigma == 0.02);
        QVERIFY(!read(QStringLiteral("metal"), false)->lossInFullWave);
        QVERIFY(!read(QStringLiteral("perfect"), true)->lossInFullWave);
        QVERIFY(!read(QStringLiteral("open"), true)->lossInFullWave);
        // Shown on the ground only where it can lose.
        const rf::NodeKind* kind = rf::nodeKind(QStringLiteral("rf_ground"));
        QVERIFY(kind != nullptr && kind->property(QStringLiteral("fullwave_loss")) != nullptr);
        QCOMPARE(kind->property(QStringLiteral("fullwave_loss"))->showIf, QStringLiteral("kind=metal|kind=impedance"));
    }

    // A ground plane is under the stack wherever the tree puts it: at
    // nought, with no place in the order to get wrong. It was put at the
    // running height, so after the passivation it sat on top, and the one
    // order the solver took was the one these checks refused.
    void aGroundIsUnderTheStackWhereverItIsPut()
    {
        const auto withGround = [](int at, bool cover) {
            rf::Model m = twoMetals();
            rf::Node& stack = m.stackNode();
            if (cover) {
                rf::Node& c = add(stack, "rf_cover", QStringLiteral("cov1"), QStringLiteral("Air"));
                set(c, "height", QStringLiteral("1[mm]"));
            }
            rf::Node ground;
            ground.type = QStringLiteral("rf_ground");
            ground.tag = QStringLiteral("gnd1");
            ground.label = QStringLiteral("GND");
            const int where = at < 0 ? int(stack.children.size()) : at;
            stack.children.insert(stack.children.begin() + where, ground);
            return m;
        };
        // Where the layers sit with no ground at all, for comparison.
        const rf::Stack bare = twoMetals().stack();
        QVERIFY2(bare.ok(), qPrintable(bare.problems.join(" | ")));
        for (const bool cover : {false, true})
            for (const int at : {0, 1, 3, 6, -1}) {
                const rf::Stack s = withGround(at, cover).stack();
                const QString where = QStringLiteral("ground at %1%2").arg(at).arg(cover ? QStringLiteral(", a cover") : QString());
                QVERIFY2(s.ok(), qPrintable(where + QStringLiteral(": ") + s.problems.join(" | ")));
                const rf::Layer* g = s.named(QStringLiteral("GND"));
                QVERIFY(g != nullptr);
                QVERIFY2(g->z0 == 0 && g->z1 == 0, qPrintable(QStringLiteral("%1: the ground at %2 to %3 m").arg(where).arg(g->z0).arg(g->z1)));
                // Nothing else moved for it.
                for (const rf::Layer& l : bare.layers) {
                    const rf::Layer* same = s.named(l.name);
                    QVERIFY(same != nullptr);
                    QVERIFY2(same->z0 == l.z0 && same->z1 == l.z1, qPrintable(where + QStringLiteral(": ") + l.name + QStringLiteral(" moved")));
                }
            }
        // The order checks still see a real mistake, past the ground.
        {
            rf::Model m = withGround(0, false);
            rf::Node& stack = m.stackNode();
            std::swap(stack.children.at(1), stack.children.at(2));   // the substrate above the oxide
            QVERIFY2(says(m.stack().problems, "substrate is not the first"), qPrintable(m.stack().problems.join(" | ")));
        }
        {
            rf::Model m = withGround(-1, true);
            rf::Node& stack = m.stackNode();
            // The cover before the last metal, the ground still after both.
            std::swap(stack.children.at(5), stack.children.at(6));
            QVERIFY2(says(m.stack().problems, "cover is not the last"), qPrintable(m.stack().problems.join(" | ")));
        }
        // Its own kind, and a cover's, are read for the solver.
        {
            rf::Model m = withGround(0, true);
            set(*m.find(QStringLiteral("gnd1")), "kind", QStringLiteral("open"));
            set(*m.find(QStringLiteral("cov1")), "kind", QStringLiteral("perfect"));
            const rf::Stack s = m.stack();
            QCOMPARE(s.named(QStringLiteral("GND"))->variant, QStringLiteral("open"));
            QCOMPARE(s.named(QStringLiteral("Air"))->variant, QStringLiteral("perfect"));
            QCOMPARE(twoMetals().stack().layers.first().variant, QString());
        }
    }

    // A ground added goes first, a substrate after it, and the rest before
    // the cover - the order of the tree being the order in z. A ground was
    // put at the end, after a cover added before it.
    void aLayerAddedGoesWhereItBelongs()
    {
        rf::Model m = rf::Model::blank();
        const QString stack = m.stackNode().tag;
        // (The starter's ground out first, to add one after the cover.)
        QVERIFY(m.remove(m.stackNode().children.front().tag));
        QVERIFY(m.add(stack, m.make(QStringLiteral("rf_cover"))) != nullptr);
        QCOMPARE(m.stackNode().children.back().type, QStringLiteral("rf_cover"));
        QVERIFY(m.add(stack, m.make(QStringLiteral("rf_ground"))) != nullptr);
        QCOMPARE(m.stackNode().children.front().type, QStringLiteral("rf_ground"));
        QCOMPARE(m.stackNode().children.back().type, QStringLiteral("rf_cover"));
        QVERIFY(m.add(stack, m.make(QStringLiteral("rf_dielectric"))) != nullptr);
        QCOMPARE(m.stackNode().children.back().type, QStringLiteral("rf_cover"));
        QCOMPARE(m.stackNode().children.at(m.stackNode().children.size() - 2).type, QStringLiteral("rf_dielectric"));
        QVERIFY2(m.stack().ok(), qPrintable(m.stack().problems.join(" | ")));
        // A substrate goes right after a ground, not under it (one at
        // most, so the blank model's is taken out first).
        rf::Model fresh;
        add(fresh.root, "rf_stack", QStringLiteral("st"));
        QVERIFY(fresh.add(QStringLiteral("st"), fresh.make(QStringLiteral("rf_ground"))) != nullptr);
        QVERIFY(fresh.add(QStringLiteral("st"), fresh.make(QStringLiteral("rf_substrate"))) != nullptr);
        QCOMPARE(fresh.stackNode().children.at(0).type, QStringLiteral("rf_ground"));
        QCOMPARE(fresh.stackNode().children.at(1).type, QStringLiteral("rf_substrate"));
        // And the help says what the code does: the ground has no place.
        const rf::NodeKind* ground = rf::nodeKind(QStringLiteral("rf_ground"));
        const rf::NodeKind* stackKind = rf::nodeKind(QStringLiteral("rf_stack"));
        QVERIFY(ground != nullptr && stackKind != nullptr);
        QVERIFY2(!ground->help.contains(QStringLiteral("last in the tree")), qPrintable(ground->help));
        QVERIFY2(ground->help.contains(QStringLiteral("wherever")), qPrintable(ground->help));
        QVERIFY2(stackKind->help.contains(QStringLiteral("ground")), qPrintable(stackKind->help));
    }

    // A value that will not read is said once: not "not a number" and
    // then the "no thickness" of the nought it was left at.
    void aBadValueIsSaidOnce()
    {
        const auto count = [](const QStringList& problems, const QString& of) {
            int n = 0;
            for (const QString& p : problems)
                if (p.contains(of)) ++n;
            return n;
        };
        {
            rf::Model m = twoMetals();
            set(m.stackNode().children.at(2), "thickness", QStringLiteral("nonsense"));
            const QStringList p = m.stack().problems;
            QCOMPARE(count(p, QStringLiteral("M1")), 1);
            QVERIFY2(says(p, "thickness is not a number"), qPrintable(p.join(" | ")));
            QVERIFY2(!says(p, "M1 has no thickness"), qPrintable(p.join(" | ")));
        }
        {   // Each of the values that is checked after it is read.
            rf::Model m = twoMetals();
            set(m.stackNode().children.at(2), "sigma", QStringLiteral("x"));
            set(m.stackNode().children.at(2), "roughness", QStringLiteral("y"));
            set(m.stackNode().children.at(1), "epsr", QStringLiteral("z"));
            set(m.stackNode().children.at(1), "tand", QStringLiteral("w"));
            set(m.stackNode().children.at(4), "sigma", QStringLiteral("v"));
            const QStringList p = m.stack().problems;
            QCOMPARE(count(p, QStringLiteral("M1")), 2);    // sigma and roughness, once each
            QCOMPARE(count(p, QStringLiteral("ILD1")), 2);  // epsr and tand
            QCOMPARE(count(p, QStringLiteral("V1")), 1);
            QVERIFY2(!says(p, "has no conductivity") && !says(p, "below 1") && !says(p, "below zero"),
                     qPrintable(p.join(" | ")));
        }
        {   // A value that reads but is wrong is still said as such.
            rf::Model m = twoMetals();
            set(m.stackNode().children.at(2), "thickness", QStringLiteral("0"));
            QVERIFY2(says(m.stack().problems, "M1 has no thickness"), qPrintable(m.stack().problems.join(" | ")));
        }
        // And the model's own list counts it once too.
        rf::Model whole = rf::Model::blank();
        for (rf::Node& c : whole.stackNode().children)
            if (c.type == QLatin1String("rf_metal")) set(c, "thickness", QStringLiteral("nonsense"));
        QCOMPARE(count(whole.problems(), QStringLiteral("thickness")), 1);
    }

    // What a file has that is not read is said, not passed over: "props"
    // for "properties" loaded every value at its default, and the model
    // said that nothing was missing.
    void whatAFileHasThatIsNotReadIsSaid()
    {
        // A blank model, written and read, reads with nothing to say.
        QString notes = QStringLiteral("unset");
        QVERIFY(rf::Model::fromJson(rf::Model::blank().toJson(), &notes).has_value());
        QVERIFY2(notes.isEmpty(), qPrintable(notes));

        QJsonObject o = QJsonDocument::fromJson(rf::Model::blank().toJson()).object();
        QJsonObject tree = o.value(QStringLiteral("tree")).toObject();
        QJsonArray parts = tree.value(QStringLiteral("children")).toArray();
        for (int i = 0; i < parts.size(); ++i) {
            QJsonObject part = parts.at(i).toObject();
            if (part.value(QStringLiteral("type")).toString() != QLatin1String("rf_stack")) continue;
            QJsonArray layers = part.value(QStringLiteral("children")).toArray();
            for (int j = 0; j < layers.size(); ++j) {
                QJsonObject layer = layers.at(j).toObject();
                if (layer.value(QStringLiteral("type")).toString() != QLatin1String("rf_metal")) continue;
                // "props" for "properties", a key no node has, and a
                // property no metal has.
                QJsonObject values = layer.value(QStringLiteral("properties")).toObject();
                values.insert(QStringLiteral("thickness"), QStringLiteral("5[um]"));
                layer.remove(QStringLiteral("properties"));
                layer.insert(QStringLiteral("props"), values);
                layer.insert(QStringLiteral("colour"), QStringLiteral("red"));
                layers[j] = layer;
            }
            for (int j = 0; j < layers.size(); ++j) {
                QJsonObject layer = layers.at(j).toObject();
                if (layer.value(QStringLiteral("type")).toString() != QLatin1String("rf_substrate")) continue;
                QJsonObject values = layer.value(QStringLiteral("properties")).toObject();
                values.insert(QStringLiteral("thicknes"), QStringLiteral("1[mm]"));
                layer.insert(QStringLiteral("properties"), values);
                layers[j] = layer;
            }
            part.insert(QStringLiteral("children"), layers);
            parts[i] = part;
        }
        tree.insert(QStringLiteral("children"), parts);
        o.insert(QStringLiteral("tree"), tree);
        const std::optional<rf::Model> read = rf::Model::fromJson(QJsonDocument(o).toJson(), &notes);
        QVERIFY2(read.has_value(), "a file with keys it does not read is still read");
        QVERIFY2(notes.contains(QStringLiteral("\"props\"")) && notes.contains(QStringLiteral("\"properties\"")), qPrintable(notes));
        QVERIFY2(notes.contains(QStringLiteral("\"colour\"")), qPrintable(notes));
        QVERIFY2(notes.contains(QStringLiteral("\"thicknes\"")), qPrintable(notes));
        // They are not read: nothing is guessed.
        for (const rf::Layer& l : read->stack().layers)
            if (l.kind == rf::Layer::Metal) QVERIFY2(l.thickness != 5e-6, "the props were read after all");
        // Many are said as many, up to a point.
        QJsonObject noisy = QJsonDocument::fromJson(rf::Model::blank().toJson()).object();
        QJsonObject noisyTree = noisy.value(QStringLiteral("tree")).toObject();
        for (int k = 0; k < 20; ++k) noisyTree.insert(QStringLiteral("extra%1").arg(k), k);
        noisy.insert(QStringLiteral("tree"), noisyTree);
        QVERIFY(rf::Model::fromJson(QJsonDocument(noisy).toJson(), &notes).has_value());
        QVERIFY2(notes.contains(QStringLiteral("and 12 more")), qPrintable(notes));
    }

    // The model as a whole: what is missing before anything can be solved.
    void aModelSaysWhatIsMissing()
    {
        rf::Model m = twoMetals();
        add(m.layout(), "rf_layer_map", QString());
        add(m.layout(), "rf_processing", QString());
        QStringList said = m.problems();
        QVERIFY2(says(said, "names no file"), qPrintable(said.join(" | ")));
        QVERIFY2(says(said, "no port"), qPrintable(said.join(" | ")));

        set(m.layout(), "file", QStringLiteral("inductor.gds"));
        m.layout().child(QStringLiteral("rf_layer_map"))
            ->props.insert(QStringLiteral("rows"),
                           QJsonArray{QJsonArray{QStringLiteral("31"), QStringLiteral("0"), QStringLiteral("M1")},
                                      QJsonArray{QJsonArray{}, QStringLiteral("0"), QStringLiteral("M9")}});
        said = m.problems();
        QVERIFY(!says(said, "names no file"));
        QVERIFY2(says(said, "no layer of the stack"), qPrintable(said.join(" | ")));

        // A port that names a metal that is not there, and one that is.
        rf::Node& port = add(m.ports(), "rf_edge_port", QStringLiteral("p1"), QStringLiteral("P1"));
        set(port, "conductor", QStringLiteral("M9"));
        QVERIFY2(says(m.problems(), "port P1 names M9"), qPrintable(m.problems().join(" | ")));
        set(port, "conductor", QStringLiteral("M2"));
        QVERIFY(!says(m.problems(), "port P1"));
        QVERIFY(!says(m.problems(), "no port"));

        // An internal port to the ground is no error, ground being no
        // layer of the stack.
        rf::Node& inner = add(m.ports(), "rf_internal_port", QStringLiteral("p2"), QStringLiteral("P2"));
        set(inner, "from", QStringLiteral("M2"));
        set(inner, "to", QStringLiteral("ground"));
        QVERIFY2(!says(m.problems(), "port P2"), qPrintable(m.problems().join(" | ")));

        // With the one bad row of the map put right, nothing is missing.
        QJsonArray oneRow;
        oneRow.append(QJsonArray{QStringLiteral("31"), QStringLiteral("0"), QStringLiteral("M1")});
        QCOMPARE(oneRow.size(), 1);
        QVERIFY(oneRow.first().isArray());
        m.layout().child(QStringLiteral("rf_layer_map"))->props.insert(QStringLiteral("rows"), oneRow);
        QVERIFY2(m.problems().isEmpty(), qPrintable(m.problems().join(" | ")));
    }

    // A port's returns given as a list:
    // a Terminal under Ports - a metal's cells under a rectangle about a
    // point, or a face - named T1, T2..., and both kinds of port's Return
    // "terminals" with the names it returns through, as a list of texts or
    // a text of them. What they name is there, a terminal and a port do not
    // share a name, and a renamed port or terminal is renamed where it is
    // named; a terminal's metal is a layer's, and follows its rename.
    void aPortsReturnsAreTheTerminalsAndPortsItNames()
    {
        const rf::NodeKind* terminal = rf::nodeKind(QStringLiteral("rf_terminal"));
        QVERIFY(terminal != nullptr);
        QVERIFY(rf::nodeKind(QStringLiteral("rf_ports"))->children.contains(QStringLiteral("rf_terminal")));
        for (const char* key : {"metal", "x", "y", "width", "height", "face"}) QVERIFY2(terminal->property(QLatin1String(key)) != nullptr, key);
        QCOMPARE(terminal->property(QStringLiteral("face"))->choices,
                 (QStringList{"none", "auto", "+x", "-x", "+y", "-y"}));
        for (const char* type : {"rf_edge_port", "rf_internal_port"}) {
            const rf::NodeKind* port = rf::nodeKind(QLatin1String(type));
            QVERIFY2(port->property(QStringLiteral("return"))->choices.contains(QStringLiteral("terminals")), type);
            QCOMPARE(port->property(QStringLiteral("returns"))->kind, rf::PropertyDef::Objects);
            QCOMPARE(port->property(QStringLiteral("returns"))->showIf, QStringLiteral("return=terminals"));
        }
        // (An internal port's From is its other return: hidden for the list.)
        QCOMPARE(rf::nodeKind(QStringLiteral("rf_internal_port"))->property(QStringLiteral("from"))->showIf, QStringLiteral("return!=terminals"));
        QCOMPARE(rf::nodeKind(QStringLiteral("rf_internal_port"))->property(QStringLiteral("return"))->defaultValue.toString(), QStringLiteral("from"));

        rf::Model m = twoMetals();
        QCOMPARE(m.make(QStringLiteral("rf_terminal")).label, QStringLiteral("T1"));
        set(add(m.ports(), "rf_terminal", QStringLiteral("t1"), QStringLiteral("T1")), "metal", QStringLiteral("M1"));
        QCOMPARE(m.make(QStringLiteral("rf_terminal")).label, QStringLiteral("T2"));
        add(m.ports(), "rf_terminal", QStringLiteral("t2"), QStringLiteral("T2"));
        add(m.ports(), "rf_internal_port", QStringLiteral("p1"), QStringLiteral("P1"));
        // (Each by its tag: a node added after it moves the others.)
        const auto node = [&m](const char* tag) -> rf::Node& { return *m.find(QLatin1String(tag)); };
        set(node("p1"), "to", QStringLiteral("M2"));
        set(node("p1"), "from", QStringLiteral("M9"));   // (unread once it names its returns)
        set(node("p1"), "return", QStringLiteral("terminals"));
        node("p1").props.insert(QStringLiteral("returns"), QJsonArray::fromStringList({QStringLiteral("T1"), QStringLiteral("T2")}));
        QCOMPARE(rf::namesOf(node("p1"), QStringLiteral("returns")), (QStringList{"T1", "T2"}));
        QVERIFY2(!says(m.problems(), "P1"), qPrintable(m.problems().join(" | ")));
        // A text of them, as a file written by hand gives it.
        set(node("p1"), "returns", QStringLiteral("T1, T2;P2"));
        QCOMPARE(rf::namesOf(node("p1"), QStringLiteral("returns")), (QStringList{"T1", "T2", "P2"}));
        QVERIFY2(says(m.problems(), "The port P1 returns through P2, which is no terminal or port of the model"), qPrintable(m.problems().join(" | ")));
        set(add(m.ports(), "rf_edge_port", QStringLiteral("p2"), QStringLiteral("P2")), "conductor", QStringLiteral("M1"));
        QVERIFY2(!says(m.problems(), "P1"), qPrintable(m.problems().join(" | ")));
        set(node("p1"), "returns", QString());
        QVERIFY2(says(m.problems(), "The port P1 returns through the terminals and ports it names, and names none"), qPrintable(m.problems().join(" | ")));
        set(node("p1"), "returns", QStringLiteral("P1"));
        QVERIFY2(says(m.problems(), "The port P1 returns through itself"), qPrintable(m.problems().join(" | ")));
        node("p1").props.insert(QStringLiteral("returns"), QJsonArray::fromStringList({QStringLiteral("T1"), QStringLiteral("P2")}));
        // A terminal's metal that is no layer, and a name a port has too.
        set(node("t1"), "metal", QStringLiteral("M7"));
        QVERIFY2(says(m.problems(), "The terminal T1 names M7, which is no layer of the stack"), qPrintable(m.problems().join(" | ")));
        set(node("t1"), "metal", QStringLiteral("M1"));
        node("t2").label = QStringLiteral("P2");
        QVERIFY2(says(m.problems(), "P2 is the name of a terminal and of a port"), qPrintable(m.problems().join(" | ")));
        node("t2").label = QStringLiteral("T2");
        QVERIFY2(m.problems().filter(QStringLiteral("P1")).isEmpty() && m.problems().filter(QStringLiteral("T1")).isEmpty(),
                 qPrintable(m.problems().join(" | ")));
        // Renamed: a terminal and a port where they are named; a layer in a
        // terminal's metal.
        set(node("p2"), "pair", QStringLiteral("P1"));
        m.renamePort(QStringLiteral("T1"), QStringLiteral("G1"));
        m.renamePort(QStringLiteral("P1"), QStringLiteral("S1"));
        QCOMPARE(rf::namesOf(node("p1"), QStringLiteral("returns")), (QStringList{"G1", "P2"}));
        QCOMPARE(rf::textOf(node("p2"), QStringLiteral("pair")), QStringLiteral("S1"));
        m.renameLayer(QStringLiteral("M1"), QStringLiteral("Au"));
        QCOMPARE(rf::textOf(node("t1"), QStringLiteral("metal")), QStringLiteral("Au"));
        // Written and read as a list of texts.
        const std::optional<rf::Model> back = rf::Model::fromJson(m.toJson());
        QVERIFY(back.has_value());
        QCOMPARE(back->find(QStringLiteral("p1"))->props.value(QStringLiteral("returns")).toArray().size(), 2);
        QCOMPARE(rf::namesOf(*back->find(QStringLiteral("p1")), QStringLiteral("returns")), (QStringList{"G1", "P2"}));
    }
};

QTEST_MAIN(TestRf25Model)
#include "test_rf25_model.moc"

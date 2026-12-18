/*
 * qucscontrol_fem.cpp - Claude's multiphysics tools: a model (.qfem) read,
 *                       made, changed node by node, its geometry and mesh
 *                       built, its studies solved, its results evaluated
 *                       and shown - as the Multiphysics panel does
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "qucscontrol.h"
#include "qucscontrol_p.h"

#include "fem3_var.h"
#include "fem_adapt.h"
#include "fem_lumerical.h"
#include "fem_optimize.h"
#include "fem_material_plot.h"
#include "fem_materials.h"
#include "fem_process_results.h"
#include "main.h"
#include "misc.h"
#include "multiphysics3ddoc.h"
#include "multiphysicsdoc.h"
#include "multiphysicspanel.h"
#include "qucs.h"
#include "rf25/rf25_model.h"
#include "rf25doc.h"
#include "simulationruns.h"

#include <optional>
#include <QColor>
#include <QPointer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUndoStack>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <unordered_map>

using namespace qucs_s::control;
using namespace qucs_s::fem;
using FNode = qucs_s::fem::Node;

namespace {

/// Whether plot group \a a is \a b again, whatever their tags: of one kind,
/// name and properties - those of \a ignored aside, which the call sets -,
/// their plots alike in order.
bool samePlots(const FNode& a, const FNode& b, const QStringList& ignored = {})
{
    if (a.type != b.type || a.label != b.label || a.enabled != b.enabled || a.children.size() != b.children.size()) return false;
    QJsonObject pa = a.props, pb = b.props;
    for (const QString& key : ignored) {
        pa.remove(key);
        pb.remove(key);
    }
    if (pa != pb) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i)
        if (!samePlots(a.children[i], b.children[i])) return false;
    return true;
}

/// A plot group of \a model's results that is \a made again (the last such),
/// or empty: fem_plot shows it rather than adding another (a group made at each call).
QString samePlotGroup(const Model& model, const FNode& made, const QStringList& ignored = {})
{
    QString found;
    for (const FNode& g : model.results().children)
        if (g.tag != made.tag && samePlots(g, made, ignored)) found = g.tag;
    return found;
}

QJsonObject nodeJson(const FNode& n, int depth)
{
    QJsonObject o{{QStringLiteral("tag"), n.tag}, {QStringLiteral("type"), n.type}, {QStringLiteral("name"), n.name()}};
    if (!n.enabled) o.insert(QStringLiteral("enabled"), false);
    // (A 3D model's part hidden or framed in its view: its Visibility.)
    if (!n.visibility.isEmpty()) o.insert(QStringLiteral("visibility"), n.visibility);
    if (n.isDefault) o.insert(QStringLiteral("default"), true);
    if (!n.props.isEmpty()) {
        QJsonObject props = n.props;
        // (An optimization's last result by what it says, not its rows of
        // history: fem_optimize action=result reads the rest.)
        if (n.type == QLatin1String("optimization") && props.contains(QStringLiteral("result"))) {
            props.remove(QStringLiteral("result"));
            o.insert(QStringLiteral("last result"), OptimizationResult::fromJson(n.value(QStringLiteral("result")).toObject()).summary);
        }
        // (A mesh convergence check's too: fem_converge action=result reads the rest.)
        if (n.type == QLatin1String("convergence") && props.contains(QStringLiteral("result"))) {
            props.remove(QStringLiteral("result"));
            const ConvergenceResult r = ConvergenceResult::fromJson(n.value(QStringLiteral("result")).toObject());
            o.insert(QStringLiteral("last result"), r.error.isEmpty() ? r.summary : r.error);
        }
        if (!props.isEmpty()) o.insert(QStringLiteral("props"), props);
    }
    if (const NodeKind* k = n.kind(); k && k->property(QStringLiteral("selection"))) {
        const Level level = k->property(QStringLiteral("level")) ? levelOf(n.text(QStringLiteral("level"))) : k->selection;
        o.insert(QStringLiteral("selection is"), describeSelection(n.selection(), level));
    }
    if (!n.children.empty()) {
        if (depth <= 0) {
            o.insert(QStringLiteral("children"), int(n.children.size()));
        } else {
            QJsonArray c;
            for (const FNode& child : n.children) c.append(nodeJson(child, depth - 1));
            o.insert(QStringLiteral("children"), c);
        }
    }
    return o;
}

QJsonArray numbers(const QVector<int>& v)
{
    QJsonArray a;
    for (int i : v) a.append(i + 1);
    return a;
}

QString lengthText(double v, const Topology& t)
{
    return formatNumber(v, 6) + QLatin1Char(' ') + (t.unitName == QLatin1String("um") ? QStringLiteral("µm") : t.unitName);
}

QJsonObject topologyJson(const Topology& t, int most)
{
    QJsonObject o{{QStringLiteral("domains"), int(t.domains.size())},
                  {QStringLiteral("boundaries"), int(t.boundaries.size())},
                  {QStringLiteral("points"), int(t.points.size())},
                  {QStringLiteral("unit"), t.unitName},
                  {QStringLiteral("objects"), QJsonArray::fromStringList(t.objectNames)}};
    QJsonArray domains;
    for (int d = 0; d < int(t.domains.size()) && d < most; ++d) {
        const Topology::Domain& dm = t.domains[std::size_t(d)];
        QStringList objs;
        for (int oi : dm.objects) objs << t.objectNames.value(oi);
        objs.sort();
        domains.append(QJsonObject{{QStringLiteral("number"), d + 1},
                                   {QStringLiteral("object"), t.objectNames.value(dm.owner)},
                                   {QStringLiteral("in objects"), QJsonArray::fromStringList(objs)},
                                   {QStringLiteral("area"), formatNumber(dm.area, 6)},
                                   {QStringLiteral("a point in it"), QJsonArray{formatNumber(dm.inside.x(), 6), formatNumber(dm.inside.y(), 6)}}});
    }
    o.insert(QStringLiteral("domain list"), domains);
    QJsonArray boundaries;
    for (int b = 0; b < int(t.boundaries.size()) && b < most; ++b) {
        const Topology::Boundary& bd = t.boundaries[std::size_t(b)];
        QStringList objs;
        for (int oi : bd.objects) objs << t.objectNames.value(oi);
        objs.sort();
        const QPointF a = t.vertices[std::size_t(bd.start)], e = t.vertices[std::size_t(bd.end)];
        QJsonObject bo{{QStringLiteral("number"), b + 1},
                       {QStringLiteral("from"), QJsonArray{formatNumber(a.x(), 6), formatNumber(a.y(), 6)}},
                       {QStringLiteral("to"), QJsonArray{formatNumber(e.x(), 6), formatNumber(e.y(), 6)}},
                       {QStringLiteral("length"), lengthText(bd.length, t)},
                       {QStringLiteral("of objects"), QJsonArray::fromStringList(objs)}};
        QJsonArray sides;
        if (bd.up >= 0) sides.append(bd.up + 1);
        if (bd.down >= 0) sides.append(bd.down + 1);
        bo.insert(QStringLiteral("between domains"), sides);
        if (bd.curve >= 0 && t.curves[std::size_t(bd.curve)].kind == Curve::Arc) bo.insert(QStringLiteral("arc"), true);
        boundaries.append(bo);
    }
    o.insert(QStringLiteral("boundary list"), boundaries);
    if (int(std::max(t.domains.size(), t.boundaries.size())) > most)
        o.insert(QStringLiteral("more"), QStringLiteral("only the first %1 of each are listed ('max' lists more)").arg(most));
    return o;
}

/// A node's parent named as Claude names it: its tag, or a part of the
/// tree by its kind ("geometry", "materials", "mesh", "results",
/// "derived", "definitions", "selections", "component", "model").
/// A process flow's step (or a flow) by its tag or its name; empty, and
/// why (the steps there are).
QString processStepTag(const Model& m, const QString& text, QString* why)
{
    const QString t = text.trimmed();
    if (const FNode* n = m.find(t); n && (n->type == QLatin1String("process") || n->type.startsWith(QLatin1String("process/")))) return n->tag;
    QStringList steps;
    for (const FNode& f : m.geometry().children) {
        if (f.type != QLatin1String("process")) continue;
        if (f.name().compare(t, Qt::CaseInsensitive) == 0) return f.tag;
        steps << QStringLiteral("%1 (%2)").arg(f.name(), f.tag);
        for (const FNode& st : f.children) {
            if (st.name().compare(t, Qt::CaseInsensitive) == 0) return st.tag;
            steps << QStringLiteral("%1 (%2)").arg(st.name(), st.tag);
        }
    }
    *why = steps.isEmpty() ? QCoreApplication::translate("QucsControl", "The model has no process flow.")
                           : QCoreApplication::translate("QucsControl", "%1 is no process flow, nor a step of one: %2").arg(t, steps.join(QStringLiteral(", ")));
    return {};
}

FNode* parentNamed(Model& m, const QString& name)
{
    if (FNode* n = m.find(name)) return n;
    if (name == QLatin1String("model") || name.isEmpty()) return &m.root;
    if (name == QLatin1String("component")) return &m.component();
    if (name == QLatin1String("geometry")) return &m.geometry();
    if (name == QLatin1String("materials")) return &m.materials();
    if (name == QLatin1String("mesh")) return &m.mesh();
    if (name == QLatin1String("results")) return &m.results();
    if (name == QLatin1String("definitions")) return &m.definitions();
    if (name == QLatin1String("derived")) return m.results().child(QStringLiteral("derived"));
    if (name == QLatin1String("exports")) return m.results().child(QStringLiteral("exports"));
    if (name == QLatin1String("selections")) return m.component().child(QStringLiteral("selections"));
    return nullptr;
}

QString formatText()
{
    return QStringLiteral(
        "A model (.qfem) is JSON: {\"format\": \"qucs-s multiphysics 1\", \"title\", \"parameters\": [{\"name\", \"expression\", "
        "\"description\"}], \"functions\": [analytic or interpolation nodes], \"components\": [{\"unit\": \"mm\", \"thickness\": "
        "\"1[m]\", \"space\": \"2D\" or \"axisymmetric\" (x is r, y is z), \"selections\": [...], \"geometry\": [features in order "
        "(an \"import\" reads a DXF or SVG \"file\"), \"form union\" last], \"materials\": [...], "
        "\"physics\": [{\"type\": \"electrostatics\", \"tag\": \"es\", \"features\": [...]}], \"mesh\": {\"size\": \"normal\", "
        "\"features\": [...]}}], \"studies\": [{\"type\": \"study\", \"steps\": [{\"type\": \"stationary\"}]}], \"results\": "
        "{\"plots\": [plot groups, each with \"plots\"; cut lines, cut points; 1D plot groups - \"x\" a global along x, "
        "semi.I_anode], \"derived\": [...]}}. A step in "
        "time: {\"type\": \"transient\", \"times\": \"range(0, 0.1, 1)\"} (heat changes in time: its materials need rho, Cp; "
        "magnetic fields' eddy currents and coils' dΦ/dt too, a coil's I0 or V0 of t; a solid's motion with its \"time\": "
        "\"dynamic\" (2D; solid.ut, solid.vt, solid.Wk); pressure acoustics (2D; acpr.pt, acpr.W); currents with \"displacement\": "
        "true (2D; a conservation's \"epsilonr\": charge relaxing, ec.Vt, J with ε ∂E/∂t, from at rest); "
        "\"method\": bdf2, euler or midpoint - the implicit midpoint rule, no damping for waves, with \"stepping\": \"fixed\" and "
        "\"dt\"); in "
        "frequency: {\"type\": \"frequency\", \"frequencies\": \"logspace(1[kHz], 1[GHz], 31)\"} (currents with \"displacement\": "
        "(σ + jωε), ec.V_im, ec.Jx_im, ec.I_a_im, ec.Y_a, the sweep's admittance matrix ec.Y_a_b (_im), ec.G_a_b, ec.C_a_b; magnetic fields' eddy currents, a "
        "solid's response, pressure acoustics; the other physics at rest at each); a sweep, first among the steps: {\"type\": \"sweep\", \"parameters\": [[\"w\", \"1, 2, 3\", \"mm\"]]}. "
        "Each solve's last log line names the sparse solver that ran (\"Solved N degrees of freedom in 1.2 s with Accelerate's LU\"): "
        "Accelerate's (macOS - its LU on macOS 26 and later) from 20,000 unknowns, Eigen's below; elsewhere MUMPS's (a "
        "complex symmetric full-wave system by its LDLT) or STRUMPACK's where the build has them, multithreaded, from their "
        "sizes up; the user's Multiphysics > Settings… chooses, QUCS_FEM_SOLVER=eigen, accelerate, mumps, strumpack or auto in "
        "the environment over it. A matrix singular to "
        "rounding - a part of the model whose value nothing sets - is refused, not solved. "
        "A node: {\"type\", \"tag\", \"label\", "
        "\"enabled\", properties...}; a geometry object's name is its label. Under a physics a feature's type is short "
        "(\"terminal\"). A material {\"material\": \"FR-4\"} takes the library's properties (a soft magnetic one its \"BH\" "
        "curve, [[B, H], ...] in T and A/m; a magnet its \"Br\"; a dielectric its loss tangent \"tand\").\n"
        "Anisotropic materials: epsilonr, sigma, k, tand, mur, alpha, n, kappa and dndT may be tensors - \"a; b; c\" along x, y, "
        "z, six items xx; yy; zz; yz; xz; xy, nine row by row - a crystal's in its own axes, its \"orientation\" turning them "
        "into the model's (x across, y up - a wafer's normal -, z out of the plane, along a waveguide): \"cut\" (\"cut\": its "
        "axis up, x, y or z; \"along\": its axis along z) or \"euler\" (euler_phi, euler_theta, euler_psi in degrees, z-x-z). "
        "Its higher tensors by named Voigt entries, \"C11=203[GPa]; C12=53[GPa]; ...\" (each named; Cji alike): stiffness \"C\", "
        "piezoelectric \"e\" (C/m²) or \"d\" (C/N: e = d C), electro-optic \"r\" (m/V), photoelastic \"p\"; a garnet's "
        "gyration \"g\". The library's crystals: Lithium niobate and Lithium tantalate (x-cut, y along z), KTP, Quartz, "
        "Sapphire (c-plane), YIG, Ce:YIG; Silicon (stiffness, photoelastic), Gallium arsenide, Indium phosphide (r41) on a "
        "(100) wafer. Electrostatics, currents and heat take the in-plane 2x2 part (a feature's own: \"anisotropy\" diagonal "
        "or symmetric, epsxx, epsyy, epsxy - sigmaxx..., kxx...; es.Dx, ec.Jx, ht.qx along it; a line's G its loss tangent's "
        "tensor); magnetics µr's (murxx, muryy, murxy); solid mechanics a material's C (\"anisotropy\": \"anisotropic\" with "
        "C on the feature; plane stress condensed) and its expansion along its axes; a \"piezo\" feature couples it to an "
        "electrostatics (\"es\" its tag) - σ = C S - eᵀE, D = εE + e S, solved in turn at rest, as one system in a Frequency "
        "Domain step (with a Damping, a resonator's resonance and antiresonance: es.Q_<name>, es.I_<name> = jωQ, es.Y_<name> = "
        "I/V, each with its _im part; es.V_im).\n"
        "Laminar flow (\"flow\", tag spf): an incompressible fluid's velocity u, v and pressure p, Navier-Stokes (\"inertia\": "
        "false - Stokes, creeping flow), quadratic velocity, linear pressure; no turbulence model (a fan's air, Re 10⁴ and more, "
        "turbulent: what it gives indicative). Features fluid (rho, mu - a material's \"mu\", Pa*s: Air's 1.814e-5, Water's 1.002e-3), "
        "init (u0, v0, p0), wall (no slip; \"moving\" with uw, vw - a lid; on the flow's own boundaries by default, an interior "
        "one only chosen by number or object: a thin wall), inlet (\"kind\": normal - U0 in along the normal, a profile of x, y "
        "and t -, velocity - u0, v0 - or pressure - p0, the total pressure of the fluid at rest outside: ρ(u·n)²/2 less where it comes in), outlet (p0; µ ∂u/∂n - p n = -p0 n; fluid coming back in, as at a pressure inlet), symmetry (no flow across, no shear "
        "along: a symmetry line, a slip wall), force (Fx, Fy per volume: weight, buoyancy of ht.T), fan (\"direction\" it blows "
        "[x, y]; \"curve\": linear - dp0 at no flow, Qmax free - or table - \"points\" [[Q, dp], ...] - its pressure rise at the flow "
        "through it; on an interior boundary a jump across it (spread over the triangles beside it), on the flow's edge an intake "
        "or exhaust at p0 ± Δp). Its variables spf.u, spf.v, spf.p, spf.U (the speed), spf.vort, spf.ux..., spf.px, spf.py, spf.divu; "
        "globals spf.Umax, spf.Q_<tag> (m³/s through an inlet, outlet or fan - a 2D model's through its thickness), "
        "spf.dp_<tag> (a fan's rise at its flow), spf.Fx_<tag>, spf.Fy_<tag> (the fluid's force on a wall, N). With no outlet "
        "the pressure is held at 0 at a node. Heat's \"fluid\" feature (k, rho, Cp; \"velocity\": flow - \"flow\" its laminar "
        "flow's tag, spf - or user with ux, uy) carries heat with the flow, ρCp u·∇T, streamline upwind stabilized; the two "
        "solved in turn (a buoyancy force of ht.T couples them both ways).\n"
        "Pressure acoustics (\"acoustics\", tag acpr), in a Frequency Domain step: the acoustic pressure p, complex (acpr.p, "
        "acpr.p_im), -∇·(∇p/ρ) - ω² p/(ρ c² (1 + jη)) = 0; in 2D in a Time Dependent step the wave equation from init (\"p0\", "
        "the fluid at rest), p0, vn, pin of t, Z real, η left out, a structure a hard wall (acpr.p, acpr.pt, acpr.vx = -∇(∫ p dt)/ρ, "
        "acpr.Ix = p vx now; globals acpr.pmax, acpr.Pout, acpr.W the energy). Features model (rho and a material's \"cs\", m/s - Air's 343.2, "
        "Water's 1481 -, eta its loss), hard (the default wall), soft (p = 0), pressure (p0), velocity (vn, inward), impedance "
        "(Z, Zim; Pa*s/m), radiation (\"wave\": plane - pin a plane wave coming in -, cylindrical in the plane or spherical about "
        "an axis, from \"center\" [x, y]: a pulsating sphere's exactly), structure (\"solid\" its tag: between the fluid and a "
        "solid, the two solved as one - a piezoelectric solid's electrostatics with them). Its variables acpr.p, acpr.p_im, "
        "acpr.pabs, acpr.Lp (dB re 20 µPa), acpr.vx, acpr.vy (and _im), acpr.Ix, acpr.Iy, acpr.vabs; globals acpr.pmax, "
        "acpr.Pout (W out through its impedances and radiations; a 2D model's through its thickness).\n"
        "Charged species (\"nernstplanck\", tag np, 2D): \"species\" names (\"Na, Cl\": np.Na, np.Jx_Na...), \"potential\": "
        "solved (Poisson's of their charge, np.V) or given (\"Vgiven\": es.V), \"T\"; features electrolyte (\"z\", \"D\" one "
        "for each species split by ';', D more than 0, \"epsr\", \"ux\", \"uy\"), init (\"c0\", \"V0\"), reaction (\"R\"), "
        "charge (\"rho\"), noflux, concentration (\"c0\", \"which\"), flux (\"N0\"), potential (\"V0\"), ground, surfacecharge "
        "(\"sigma\"), electrode (\"name\", \"drive\": potential with \"phis\" of t, or current with \"I0\"; \"Eeq\", \"i0\", "
        "\"alphaa\", \"alphac\", \"n\", \"nu\" each species' coefficient in Red -> Ox + n e-, \"kinetics\": bv or concentration "
        "with \"cref\": Butler-Volmer, np.I_<name>, np.phis_<name>) - on a boundary a later one over an earlier one's; at rest and in "
        "time; np.rho, np.Ix, np.Iy, np.N_<name>, np.Q. "
        "Magnetic fields (\"magnetic\", tag mf): A out of the plane (round the axis); features ampere (\"constitutive\": \"mur\" or "
        "\"bh\"), current (Je), coil (\"name\", \"conductor\": \"single\" - its current's distribution found, the skin effect - or "
        "\"multi\" with \"N\" turns; \"I0\" (of t in time); a single one's \"role\": current - the default, a port of the coils' matrix -, voltage "
        "with \"V0\", floating - no net current - or grounded - no voltage between its ends, as a conductor with no coil, its "
        "current mf.I_<name> found: an odd mode's half-model's ground, not one fed -1 A), magnet (\"direction\", Br), insulation "
        "(A = 0, on the outside), potential, pmc, surfacecurrent; the physics' \"reference\" (a coil's name) gives the matrix "
        "reduced against it, mf.Lr_i_j and mf.Rr_i_j (Z_ij - Z_ir - Z_rj + Z_rr). A layout: an \"import\" of a .gds/.oas \"file\" (\"cell\", \"layers\": \"1/0, 2/0\") makes an object per "
        "layer, name_layer_datatype; a \"crosssection\" cuts one from \"start\" to \"end\" (µm) into its \"stack\" rows [name, layer "
        "(empty: all along the cut), z, thickness] - an object per row. A process: a \"process\" (Process Flow: \"grid\", \"minimum\"; "
        "its window \"x0\", \"width\", or a layout's cut - \"file\", \"start\", \"end\", \"origin\") of \"features\", its steps in order: "
        "\"substrate\" (\"material\", \"thickness\", \"orientation\": 100, 110, 111; its surface at y = 0) or \"stack\" (\"layers\": "
        "[name, material, thickness] from the bottom), then \"deposit\" (\"thickness\", \"mode\": conformal, planar or "
        "directional; masked: a lift-off), \"etch\" (\"depth\" or \"stop\" - a material it runs to; \"mode\": anisotropic, "
        "isotropic, tapered with \"angle\", crystal - {111} walls from the wafer's surface; \"materials\" it etches, "
        "\"selectivity\" [material, S], \"stopratio\", \"overetch\"), \"planarize\" (\"height\" or \"to\" a material), "
        "\"strip\" (\"material\", where exposed), \"epitaxy\" (\"selective\": on crystal alone), \"fill\" (\"height\" or "
        "\"thickness\"); a step's mask: \"mask\": layer (\"layer\" 1/0, \"polarity\" drawn or undrawn) or openings "
        "(\"openings\": \"1, 2; 4, 5\"), with \"bias\" and \"resist\". Each step's region an object named as its step (its label, "
        "else its tag; a stack's by its rows); fem_build \"until\" a step shows the structure as it leaves it. Its dopants (on a "
        "grid of the flow's \"dy\", \"dx\", \"depth\"): a substrate, a stack's row ([name, material, thickness, dopant, "
        "concentration]), a deposit or epitaxy doped as made (\"dopant\", \"concentration\" cm⁻³); \"implant\" (\"species\" B, P, "
        "As, BF2, Zn..., \"energy\" keV, \"dose\" cm⁻², \"tilt\" degrees, \"rotation\" degrees (from the wafer's ⟨110⟩ flat to "
        "+x), \"profile\" pearson, gaussian, dual with \"channel\" [material, fraction, Rp, ΔRp, γ, β], or crystal - a "
        "binary-collision Monte Carlo through the crystal (the substrate's orientation 100, 110, 111) and its amorphous cover, "
        "its channelling worked out, the tilt in it (\"divergence\" degrees, 1; \"temperature\" 300[K]; \"ions\" 50000; "
        "\"seed\" 1; silicon alone, checked against SIMS for P into (100) at 15-200 keV, other ions warned of; a background "
        "job, kept for the same beam and cover) -, \"moments\" [material, Rp, ΔRp, γ, β, lateral] over those found - B, P, "
        "As in silicon a table's, the rest transport theory; \"normal\": true when they are along the normal (taken at the "
        "tilt), not projected again -, a mask and its resist; its report the moments (a dual's channelled part, the Monte "
        "Carlo's own and its ions), where the ions stopped (backscattered too), the amorphous depth); \"diffuse\" (\"temperature\" and \"time\", or \"recipe\" [time, temperature] rows; "
        "\"model\" fermi, constant or defects (+1 interstitials, TED); \"source\" and \"surface\" a predeposition; "
        "\"parameters\" [species, material, D0|Ea|Dm0|Em|Dmm0|Emm|Dp0|Ep|Dsq0|Esq|Cref|Css0|Ecss|tau0|Etau|loss|fI|m:<material>|"
        "h:<material>, value]); \"oxidize\" (\"ambient\" dry or wet, \"rates\" massoud or dealgrove, \"pressure\", \"factor\", a "
        "mask, \"beak\", \"B\" and \"BA\" given - the oxide a region named as the step, 0.44 of it silicon, its dopants swept); "
        "\"intermix\" (a III-V stack's sublattices: \"diii\", \"eiii\", \"dv\", \"ev\" at \"tref\"; masked, \"enhance\" where "
        "open). A semiconductor's doping \"profile\": \"process\" takes them (\"species\" a list, else all); a quantum wells "
        "physics an intermixed well's bands. fem_plot with \"step\" plots a step's state (pf1.net by default; pf1.B, pf1.B_a "
        "active, pf1.Nd, pf1.Na, pf1.I, pf1.x_In, the flow's tag their prefix), with \"sims\" its profile down x on a log axis "
        "(\"measured\": a SIMS CSV with it); fem_evaluate with \"step\" (and \"x\") its values there and down its column: pf1.xj, "
        "pf1.Rs, pf1.tox, pf1.dose_B. "
        "An optimization: top-level \"optimizations\": [{\"type\": \"optimization\", \"tag\": \"opt1\", \"study\": \"std1\", \"method\": \"cmaes\", \"maxiter\": 50, "
        "\"variables\": [[\"d\", \"\", \"0.2[mm]\", \"3[mm]\", \"LOG_DOUBLE\"]], \"objectives\": [[\"es.C11\", \"TARGET\", \"200[pF]\"], [\"ht.Tmax\", \"LE\", \"350[K]\"]]}] - parameters "
        "varied in their ranges, each candidate a solve; fem_optimize runs it, its \"result\" kept in the node by the run. Its kind below lists what it takes.\n"
        "A mesh convergence check: top-level \"convergences\": [{\"type\": \"convergence\", \"tag\": \"conv1\", \"study\": \"std1\", \"tolerance\": \"0.001\", "
        "\"values\": [[\"es.C11\", \"\", \"\"], [\"ht.Tmax\", \"1e-4\", \"0.01[K]\"]]}] - each row an expression, its own tolerance, an absolute error enough for it; "
        "fem_converge with \"method\": \"adaptive\" runs it, its \"result\" kept in the node by the run; \"mesh/adapted\" under the mesh node holds a refined mesh's "
        "sizes once kept. Its kind below lists what it takes.\n"
        "A line's R, L, G, C: a \"lineparams\" of \"method\": \"rlgc\" "
        "(es's \"terminal\", mf's \"conductor\" coil and \"return\"), its study a stationary es step then a frequency mf step - "
        "n_eff = β/k0 (epsilon_eff its square) and epsilon_eff_qs = C/C0; coupled lines: \"terminal\": \"1, 2\" and as many "
        "\"conductor\" coils, their C, C0, L, R, G matrices (C_1_2...) and modes - a symmetric pair's even and odd (Z0_odd, "
        "n_eff_even, alpha_odd, epsilon_eff_qs_even, Zdiff, Zcm), others' 1, 2... by n_eff with their V_, I_ and Zc_; "
        "\"exports\": touchstone (\"line\", \"length\", \"zref\"; coupled lines a 2N-port, a pair's \"mixed\": true mixed-mode), "
        "spice (\"what\": line or matrix; coupled lines as sections), qucspart (an RLCG subcircuit; a pair's a CTLIN part), "
        "lumericalmode (\"materials\": indices or library, \"step\", \"modes\"), lumericalcharge (\"strip\"), lumericalmqw (\"materials\": model "
        "or database) - their \"physics\", \"run\" and \"file\" too, a Lumerical script of the model - "
        "fem_export writes them.\n"
        "Waves: \"modes\" (tag emw) - a waveguide cross-section's modes, a \"mode\" step {\"frequency\": \"1550[nm]\" (Hz or a "
        "wavelength), \"modes\": 4, \"neff\": the index to search about, \"track\": a selection (those most in it, emw.Gamma), "
        "\"polarization\": \"te\" or \"tm\" (one alone: emw.TEfraction, of the transverse |E|² the part along x, at 1/2 or "
        "more is TE - a strip's lateral TE modes kept from outranking a slab's TM0)}; features wave (\"constitutive\": \"n\" - n, kappa - or "
        "\"epsilonr\"; \"anisotropy\": \"diagonal\" with nx, ny, nz or \"tensor\" with epsxy, epsxz, epsyz too - xz and yz "
        "couple Ez, the modes then found by β, a magnetized garnet's forward ones; kappa, tand, sigma one or three along x, y, z "
        "(a sheet as a thin layer: σ; 0; σ); a material's crystal turned; \"thermooptic\" with T, Tref and the material's dndT; "
        "\"electrooptic\" - Pockels' r, the material's or \"r\", the field Ex, Ey, Ez (es.Ex, es.Ey); \"photoelastic\" - p, "
        "\"strain\" a solid's tag; \"magnetooptic\" - \"magnetization\" x, y or z, g), sheet (on an interior boundary: "
        "\"model\" graphene - muc, tau, T, Kubo's - or user - sigmas, sigmas_im (σs - j sigmas_im) -; emw.Psheet, emw.loss_sheet), pml, "
        "pec (the outside by default), pmc; each mode a solution (\"mode\" picks one) with emw.neff, emw.loss (dB/m), emw.alpha, "
        "emw.loss_gap (dB/m absorbed across a gap: what a photodiode turns into pairs), emw.TEfraction, and fields emw.Ex... "
        "emw.Sz, emw.n, emw.Qh and "
        "emw.Qgap (W/m³ absorbed, the mode at 1 W), emw.alphagap. A wave feature's \"electroabsorption\": true adds a direct "
        "gap's absorption and the Franz-Keldysh effect - its material's Egd, mr, Afk (Germanium, Germanium on silicon: 0.80 and "
        "0.773 eV; override Egd for GeSi) or \"easource\": \"user\" with them; \"Fea\" the field (semi.normE), \"Ebroad\" "
        "a Gaussian broadening (8[meV]) - and emw.dloss_EA, emw.dalphaEA what the field adds: an electroabsorption modulator's "
        "loss against its bias (stationary semi then a mode step, swept). A derived value \"confinement\" (\"selection\" the "
        "core's domains, \"kind\": e2 - |E|²'s share, the usual Γ -, power - Sz's -, or index - (c ε0/2) ∫ n |E|² there over "
        "∫ Sz, ∂neff/∂n: a modal gain's Γ, a Δn there moving neff by Γ Δn) gives each mode's Γ without cut lines (a TM mode's "
        "normal E jumps at an index step). \"waves\" (tag ewfd) - waves in the plane (\"polarization\": \"ez\" or \"hz\") in a "
        "frequency step; features wave, pml, pec, pmc, scattering (\"incident\": \"plane\" with E0, angle), port (\"name\", "
        "\"excite\") - S-parameters ewfd.S21, S21_im, S21dB, S21_abs, S21_arg, and the first port fed's reflectance, "
        "transmittance, absorptance ewfd.R, ewfd.T, ewfd.A; a touchstone export \"of\": \"ports\" writes them; Hz "
        "takes ε's in-plane tensor (a port's medium's axes along and across it). A unit cell (a grating, a film, a "
        "metasurface): \"periodic\" on its two opposite walls in one selection ({\"of\": [all its layers], \"side\": "
        "[\"left\", \"right\"]}; \"floquet\": \"port\" by default - the fed periodic port's kF -, \"continuity\", or "
        "\"given\" with kx, ky), meshed alike; \"periodicport\" on its top and bottom, one period long in one material "
        "(\"name\", \"excite\" - one fed, at \"angle\" degrees from its normal toward +x, amplitude E0): a plane wave in and "
        "each diffraction order out without reflection - ewfd.R, ewfd.T, ewfd.A, each propagating order's ewfd.R_0, R_1, R_n1 "
        "(n1: -1) and ewfd.T_0... (T_<port>_<m> with more ports), the zeroth's fields ewfd.r_0, r_0_im, t_0, t_0_im, ewfd.kF; "
        "the log lists the orders and their angles. Ez is TE (s), Hz TM (p). Point sources: \"dipole\" (\"position\" [x, y] in "
        "the geometry's unit, inside the physics' domains; px, py - in the plane, Hz - and pz - out of it, Ez - in C, per "
        "metre of z; \"phase\" degrees) and \"linecurrent\" (position, I, phase; Ez): ewfd.Psource the power they give (W/m), "
        "ewfd.Psource0 the same sources' in a homogeneous medium (in 2D the same in every one), ewfd.Purcell their ratio; "
        "ports not fed (\"excite\": false) take what reaches them, ewfd.Pport_<name>; a fed port or a plane wave coming in "
        "with them refused; the mesh four times finer about each; in a lossless medium, not a PML (said). An array scan - "
        "one source in a periodic structure from its unit cell: \"periodic\" with \"floquet\": \"scan\", \"points\" (32) and "
        "\"sampling\" (\"anomalies\": clustered about Rayleigh's anomalies, where an order grazes a lossless outer medium; "
        "\"even\": the trapezoid rule, the same as a supercell of N cells), a dipole or line current in the cell, PMLs or "
        "periodic ports not fed above and below: ewfd.Psource, ewfd.Purcell and the field one source's, ewfd.Pport_<name> "
        "what it sends out by each periodic port; the log says what half the points give (a guided mode that loses little "
        "wants many). "
        "\"resonator\" (tag emr) - an axisymmetric component's body of revolution (x = r, y = z, the axis x = 0, nothing at "
        "x < 0), its cavity modes of one azimuthal order (E ∝ e^(-jmφ), \"m\" 0, 1, 2...; m and -m alike), full-vector - E_r, "
        "E_z on edge elements, E_φ on nodes, \"order\" 1 or 2 - by an \"eigenfrequency\" step {\"around\": a free-space "
        "wavelength (980[nm]) or a frequency, \"count\": 6 - the modes nearest it}: each mode a solution (\"mode\" picks "
        "one), its complex eigenfrequency emr.freq, emr.freq_im, emr.lambda0 and emr.Q = Re ω / 2 Im ω (infinite with nothing "
        "lossy or open), emr.m; a pml (cylindrical about the axis: r stretched where it is along r) for an open cavity's Q "
        "(the modes mostly in it left out, said); pec (the outside by default), pmc; materials by n, kappa (a metal's too) "
        "or epsilonr, one or three along r, z, φ. Fields at φ = 0 emr.Er, Ez, Ephi (each _im too), Hr, Hz, Hphi, normE, "
        "normH, Sr, Sz - the largest |E| outside the pml 1 V/m. m 0 splits into TE0n (E_φ alone) and TM0n, m 1 holds "
        "HE1n and EH1n, m 2 HE2n... (an LP mode's vector parts); fem_solve lists each mode's lambda0 and Q to seven figures - "
        "the solve's on its mesh, not its accuracy (a VCSEL's LP11 splitting, some pm, wants a finer mesh than its modes: solve "
        "again finer before reading it). A pml's \"reflection\" its strength (1e-6). Modes of Q near 1, mostly in the layers, "
        "are left out with the layers' own. "
        "Its stored energy emr.U (½ ε0 ∫ Re ε |E|², the layers left out) and loss emr.Ploss = ω U/Q; emr.we its density, "
        "emr.epsr Re ε. The step's \"keep\": the mode the steps after see (its number, 0 the highest Q) - a laser's.\n"
        "Lasers: a semiconductor's \"laser\" feature on its gain region (its wells) lases in a resonator's kept mode "
        "(\"mode\": emr) - the mode's photons S solved with the carriers: (G - 1/τp) S + β Rsp = 0, τp = Q/ω, G = Σ v g(N) Π "
        "(Π each node's share of the mode's energy, v = c/\"ng\"), Rsp its radiative recombination (a radiative feature there), "
        "the stimulated recombination v g S Π taken from the carriers; \"gain\": logarithmic (g0, Ntr, Ns), linear (a, Ntr) "
        "or quantum - a quantum wells physics' (\"wells\") TE (\"polarization\") gain at the mode's photon energy "
        "tabulated over \"points\" densities from \"Nmin\" to \"Nmax\", a Spectrum step's options (\"spectrum\", else its "
        "study's first; disabled, it is only read; its line \"sech\"); \"carrier\": mean (√np), electrons or holes; "
        "\"beta\", \"eta\" (the loss's share out). Give the gain region's material \"kappa\": \"0\" - its absorption is the "
        "gain's, not the cold cavity's. semi.S, semi.Pout, semi.G, semi.Gnet, semi.Gamma, semi.gth, semi.gmean, "
        "semi.Istim, semi.Isp, semi.Nact, semi.tauph (the photon lifetime; semi.taup is the holes' SRH lifetime); semi.gain, "
        "semi.Rst. Refused: a second laser feature; ng below 1; beta or eta outside 0 to 1; a, g0 not above 0; Ntr, Ns below 0; "
        "Nmin not below Nmax; no spontaneous emission (beta 0, or no Radiative on the gain region); a mode that loses "
        "nothing (Q infinite); quantum gain in a step other than a Laser L-I step; a negative keep. A \"laser\" step {\"contact\": \"anode\", "
        "\"voltages\": \"range(1.3, 0.02, 1.9)\", \"physics\": [\"semi\", \"qw\"]} after an eigenfrequency step: each "
        "voltage a solution (from the last), the log its threshold and slope; a 1D plot group's \"x\": \"semi.I_anode\" "
        "for the light against the current. "
        "A stationary or frequency step's \"adaptive\": true refines the mesh where the error is largest (\"adaptsteps\" times; in frequency, the last one's).\n"
        "Semiconductors: \"semiconductor\" (tag semi, \"T\"; \"space\": \"1d\" solves it along a line across its layers - "
        "\"axis\" y or x, \"at\", \"h1d\" - each node then of its coordinate: a stack under a mesa, its contacts where the line "
        "ends, its currents through the narrowest of its domains, at rest alone) - drift and diffusion of electrons and holes on linear elements; a "
        "domain whose material has a band gap Eg is a semiconductor (Silicon, Germanium, Gallium arsenide, Indium phosphide, "
        "Gallium nitride, Germanium on silicon, the III-V and II-VI compounds, Silicon germanium), else an insulator (the "
        "potential alone; Hafnium, Zirconium, Titanium and Aluminium oxide among them); its material's texts read T, the "
        "physics' temperature (the library's gap Varshni's, Nc, Nv, mobilities of T); heterojunctions between them by "
        "Anderson's rule (their chi, Eg, Nc, Nv: Ge on Si's bands step 0.05 and 0.52 eV; a node on one the narrower gap's); its \"TL\" a lattice temperature for "
        "the mobilities (a heat physics' ht.T, (TL/300 K)^-zeta; semi.H the carriers' heat, Joule and recombination's, for "
        "its source: solved in turn). Each feature's parameter as set on it, else its material's (the library's semiconductors "
        "carry their own: Caughey-Thomas, saturation, Fossum, Auger caun/caup, radiative copt, impact iian..., band-to-band "
        "bbtA...; fem_describe what=material shows them), else silicon's (said in the log). Features: model (\"source\": "
        "material or user - epsilonr, Eg, chi, Nc, Nv, mun, mup; \"mobility\": \"doping\" for Caughey-Thomas; \"saturation\" with vsatn, vsatp, \"driving\": "
        "current (each carrier's quasi-Fermi gradient) or field; \"surface\": true for Lombardi's scattering at the nearest "
        "insulator's interface (Bn, Cn, lambdan, deltan, Bp..., lcrit); zetan, zetap; \"fermi\": true for Fermi-Dirac "
        "statistics; \"bgn\": true for Slotboom's narrowing (Ebgn, Nbgn, Cbgn); \"incomplete\": true for dopants ionized "
        "in part (Ed, gd, Ea, ga): semi.Ndi, semi.Nai), doping (\"dopant\": donor or "
        "acceptor; \"profile\": uniform with N0, box with N0, position, size, dj, Nb, implant with dose, Rp, dRp, dRl, "
        "surface (y), x1, x2 (a mask's window) and an anneal's D0, Ea, Ta, ta, or expression with N - another physics' u, "
        "a diffusion solved in time), srh (taun, taup, Et), auger, radiative, stimulated (c, Jth, t: a laser's, semi.Istim), "
        "impact (\"model\": material, silicon or user an, bn, "
        "ap, bp...; \"currents\": false for the ionization integrals alone - semi.In, semi.Ip, semi.Mn, semi.Mp, semi.Emax: "
        "breakdown where they reach 1), btbt (\"kind\": hurkx or generation; A, B, gamma), quantum (Schrödinger-Poisson: "
        "\"electrons\", \"holes\", nq/pq from a quantum wells physics' qw.n, qw.p - with a states step's \"consistent\": "
        "true, \"iterations\", \"sptolerance\"), generation (G), optical (a waveguide photodiode's light: \"mode\" the modes tag, \"P0\", \"eta\", "
        "\"RL\" - each photon its mode loses across the gap a pair, averaged over the thickness as the device's length; its "
        "study a stationary semi, a mode emw, a stationary semi: semi.Gop pairs/s, semi.Iop = q Gop, semi.Pin - a responsivity "
        "semi.I_k/semi.Pin -; then a frequency step: semi.Hop_<name>, semi.HopRL_<name>, the photocurrent modulated per pair, "
        "its bandwidth), ohmic (\"name\", \"V0\"), schottky (name, V0, phiB), gate (name, V0, phim: on an "
        "oxide's boundary), charge (rhos), polarization (wurtzite's bound charge -ΔP·n at interfaces between nitrides - their "
        "materials' compounds GaN, AlN, InN, AlGaN, InGaN, InAlN -, Psp and the piezoelectric part on \"substrate\"'s lattice; \"axis\" "
        "y or x the c axis, \"polarity\" metal or nitrogen: an AlGaN barrier on GaN's 2DEG), traps (an interface's: \"kind\" acceptor or donor, \"distribution\" level with "
        "Nit, Et or uniform with Dit, Elow, Ehigh, levels; sigman, sigmap, vth - their charge and recombination, small-signal "
        "their time), fn (Fowler-Nordheim through an insulator: phiB, mox - semi.Ifn after the solve). Globals semi.I_<name> (A into the device), semi.V_<name>, semi.Q_<name>; a frequency "
        "step after a stationary one gives the small-signal semi.G<a><b>, semi.C<a><b> (semi.C_a_b for longer names). Variables "
        "semi.V, semi.n, semi.p, semi.Ndop, semi.Ec, semi.Ev, semi.Efn, semi.Efp (J: unit eV), semi.Jx, semi.normJ, semi.R. Sweep "
        "a contact's voltage as a parameter (each point starts from the last). A modes wave feature's free carriers, N and P "
        "(\"Ncarriers\", \"Pcarriers\": semi.n, semi.p by default), at the mode's wavelength: \"plasma\": true - "
        "\"plasmamodel\" soref (silicon's, its absorption too), drude (-(q²λ²/8π²c²ε0 n)(N/me + P/mh), the material's me and "
        "its γ1, γ2's conductivity mass, or \"mepl\", \"mhpl\"; a III-V's) or user (dndN, dndP); \"fca\": true - free-carrier "
        "absorption σn N + σp P as λ² (the material's sigmaFCn, sigmaFCp, InP's family 1e-18 and 2e-17 cm², or \"fcasource\": "
        "\"user\"; with soref refused: counted twice); \"bandfilling\": true - Burstein-Moss, of the material's Eg (Egd), me, γ1, "
        "γ2 and Afk (a measured edge: the library's InP 1.16e5 per cm, Aspnes and Studna's) or Ep with Sommerfeld's excitonic "
        "enhancement of its epsilonr (\"bfexciton\"), Fermi-Dirac at \"Tbf\", Kramers-Kronig's Δn, the edge bleached no more "
        "than the medium absorbs (\"bfholes\"; or \"bfmodel\": \"user\" with Pbfn, Pbfp per carrier); emw.dncarriers, "
        "emw.alphacarriers. "
        "\"kerr\": true - Δn = ½ n³ R (|E|² - E0²) along x, y, z (\"Rkerr\" one or three in m²/V², \"E0kerr\"; the field Ex, "
        "Ey, Ez); \"qwabsorption\": true - a quantum wells physics' (\"qwtag\") absorption and Kramers-Kronig index at the "
        "mode's photon energy of the field at each point (\"Fqw\": semi.Ey), the wells solved at \"Fpoints\" fields to ±\"Fmax\" "
        "with a Spectrum step's options (\"spectrumstep\", one disabled too; its energies the window round the photon's), Δn "
        "from \"F0qw\" - emw.alphaqwTE, alphaqwTM, dnqwTE, dnqwTM. A derived value \"perturbation\" (\"dn\": "
        "emw.dncarriers, \"dalpha\": emw.alphacarriers, any expressions; \"selection\"; \"length\"; \"bias\": the swept "
        "parameter) gives each mode's dneff = (c ε0/2) ∫ n Δn |E|² / ∫ Sz, dalpha, dloss (dB/cm), dphi; along a sweep from its "
        "first point dphi_sweep and VpiL (V·cm; with a bias of no unit, cm times its unit). A mode step keeps \"minneff\" (an "
        "index above), \"maxloss\" (dB/cm below), \"tefraction\" (with a polarization: TE at it or more, TM at 1 less it or "
        "less) and \"choose\"s the mode shown and evaluated by default: first, share (most in \"track\"), te, tm (the "
        "TE-like, TM-like of the highest index: TE fraction over, under a half) - a plot group's \"mode\" 0, a 1D plot "
        "group's \"modes\" and a derived value's \"solutions\" \"auto\" (the chosen one where the step chose one; \"all\", "
        "\"chosen\" too; \"selected\" the plot group's or the export's own point, time, mode). \"track\" chooses by the "
        "share in its domains about the step's own \"neff\" (its \"follow\" then not followed). A \"mode\" asked that a "
        "solution has not is refused. An export \"fieldexport\" writes \"expressions\" on a grid (\"from\", "
        "\"to\", \"nx\", \"ny\") or at the mesh's nodes (\"where\": nodes) as csv, npy or dat. A mesh feature \"layered\" "
        "(\"selection\" rectangles of a stack, \"axis\" y, \"hlateral\", \"count\" across each layer) meshes thin layers as "
        "a grid of stretched triangles, not refined.\n"
        "Rays: \"rays\" (tag gop, Geometrical Optics; a stationary step traces them) - features medium (n, kappa from the "
        "material or \"source\": \"user\"; n may vary with x, y, lambda0, a field: graded, dispersive, thermal), point "
        "(\"position\", \"angle\", \"spread\" in degrees), beam (\"start\", \"end\", \"angle\", \"profile\" uniform or "
        "gaussian with \"waist\"), boundary (released normal to boundaries) - each with \"count\", \"P0\", \"lambda0\" (\"450[nm], "
        "650[nm]\") - mirror (R), absorber, coating (no reflection), detector (\"name\", \"stop\"). Globals gop.N, gop.Pin, "
        "gop.Pabs (absorbed in the media; gop.Q per volume, a heat source), gop.P_<det>, gop.x_<det>, gop.y_<det>, gop.rms_<det>, "
        "gop.opl_<det>. A plot group's \"rayplot\" draws them (\"by\": wavelength, power, release, single). In a 3D model "
        "the same \"rays\": point and beam take \"origin\" and \"direction\" (\"x, y, z\", the origin in the geometry's unit; "
        "a point's \"spread\" a cone's half-angle; a beam's \"radius\" its disc's), \"polarization\" unpolarized or "
        "\"linear\" with \"evector\"; walls traced as the plan's lines and arcs; also gop.z_<det> and gop.dop_<det> (degree "
        "of linear polarization); a \"plotgroup3d\" takes \"rayplot\".\n"
        "Quantum wells: \"quantum\" (tag qw, Schrödinger's effective-mass equation of electrons, heavy and light holes) - "
        "\"space\": \"1d\" (a line across the layers through \"at\", elements of \"h1d\" - 0.1[nm] by default, a plain number "
        "metres; the error as h⁴, 0.5[nm] about 0.2 meV, fine for thick stacks; free in the layers' plane; about an axis "
        "along it, \"axis\": \"y\" - a VCSEL's wells) or "
        "\"2d\" (the cross-section: wires; dots about an axis); \"axis\": the growth axis y or x; \"substrate\" (a material, "
        "a compound or a lattice constant: biaxial strain); \"F\" (V/m along the axis: the Stark effect); \"V\" (another "
        "physics' potential, semi.V); \"T\"; \"electrons\", \"heavy\", \"light\". Bands from each material's \"compound\" "
        "(GaAs, AlAs, InAs, InP, GaP, GaSb, AlSb, InSb; alloys AlGaAs, InGaAs, InAlAs, GaInP, GaAsP, InAsP, GaAsSb with \"x\", "
        "InGaAsP In1-xGaxAsyP1-y and AlGaInAs AlxGayIn1-x-yAs with \"x\", \"y\" - library entries such as Indium gallium "
        "arsenide) or its Eg, VBO (or chi), me, gamma1, gamma2. A property given on the material or its library entry is used "
        "over the compound's in every physics (the library's Indium phosphide 1.344 eV in qw and semi alike): Eg given (or "
        "\"lambdag\", a gap wavelength: Eg = hc/λg, \"1.3Q\" 1.3[um]) is the gap at 300 K, moved with T as the compound's, the "
        "conduction band moving (VBO the compound's unless given); \"composition\": \"gap\" solves the alloy for hc/λg at 300 "
        "K instead - a ternary's x, a quaternary's x and y on \"lattice\" (InP) - every property of that composition. "
        "\"bands\": \"measured\" takes gaps fitted to 300 K "
        "measurements (InP 1.344, In0.53Ga0.47As 0.750, In0.52Al0.48As 1.46, InGaAsP within 7 meV of Nahory's, the 1.3 µm "
        "AlGaInAs 0.954) instead of Vurgaftman's, 9-16 meV off in the InP family. A feature material with \"source\": "
        "\"user\" gives Ec, Ev (of x, y), me, mhh, mlh, mhhp, mlhp, Ep, nr, epsilonr, gamma3 and Delta (the k·p bands'); with "
        "\"crystal\": \"wurtzite\" (c along the axis) A (A1-A6, six numbers), Dcr, Dso, mep (the electron across c), Epz (TM's Ep), "
        "exx (given strain) with ezz or C13, C33, D (D1-D6), a1, a2, Psp, e31, e33 - Ev Chuang and Chang's reference (the heavy holes' "
        "top Ev + Dcr + Dso/3 unstrained). The nitride compounds (GaN, AlN, InN, AlGaN, InGaN, InAlN: Vurgaftman and Meyer's) are "
        "wurtzite too, on the physics' \"substrate\"; one crystal a stack. Its "
        "\"valleys\" (either source; 1D wells): Si(100), Si(110), Si(111), Ge(100), Ge(110), Ge(111) (each with \"ml mt\" if not "
        "0.916 0.190 or 1.59 0.0815) or \"g mz md [dE]; ...\" - each set a ladder of electron states of its own (mz along the axis, "
        "md in the plane, g valleys), merged by energy (qw.Ve1... each state's set), carriers summed in qw.n; no optical "
        "spectrum with them. With etan or etap a well's carriers per area: qw.Ne1, qw.Nhh1... each state's, qw.Ns, qw.Ps, "
        "qw.Nv1... each valley set's (1/m²: shown in 1/cm²). "
        "\"polarization\" (wurtzite, 1D): periodic (no drop across the physics: an MQW's period) or ends (its first layer no field) - "
        "the layers' fields from their Psp and piezoelectric parts, screened by a spectrum's carriers (a loop, said in the log); "
        "\"polarity\" metal or nitrogen. "
        "\"valence\": \"kp4\" or \"kp6\" (1D wells) makes the holes Luttinger and Kohn's 4x4 or the 6x6 with the split-off "
        "band - mixed as the in-plane k grows, Burt and Foreman's operator order across interfaces -, \"kp8\" Kane's 8x8 (the "
        "electrons too, non-parabolic: their energies, masses and densities from it; qw.Ec1... in a bands step; Ep lowered where "
        "the conduction band's remote term would be below a free electron's, said in the log; no excitons), \"inplane\" axial (the "
        "default: Chuang's, the Lumerical one), 100, 110 or average (four directions, four times the work); a k·p spectrum's cost "
        "grows with the line's equations and the step's \"kpoints\" (121): \"h1d\" 0.25[nm] is near 0.1's. A \"bands\" step {\"kmax\": \"1.5[1/nm]\", "
        "\"points\": 41, \"states\": 4} makes each k a solution: qw.k (shown in 1/nm), qw.Ev1... (each state, Kramers' pairs both; \"bound\": true every one bound in the wells too, above the valence band edge where the stack ends - the log says how many; a graph's or a global's qw.Ev* each of them). Features zero (ψ = 0 where it ends: a "
        "hard wall - a state a few meV below the barriers' top feels it; thick barriers) and flux (∂ψ/∂n = 0, 2D). A \"states\" step "
        "{\"states\": 4} makes each state a solution (\"mode\" picks one): qw.Ee1, qw.Ehh1, qw.Elh1... (J, shown in eV), "
        "qw.E_e of the one selected, qw.Eg and qw.lambda (the effective gap), qw.Ee1hh1 and the overlap qw.Oe1hh1, qw.pos_e, "
        "qw.bound_e; variables qw.P_e (|ψ|²), qw.psi_e, qw.wave_e (a level with its |ψ|²: a band diagram), qw.Ec, qw.Ehh, "
        "qw.Elh, qw.Ev, qw.me, qw.strain. A \"spectrum\" step {\"energies\": \"linspace(0.75[eV], 0.95[eV], 201)\" (or "
        "wavelengths), \"states\", \"linewidth\" (half width at half maximum, eV), \"lineshape\" (lorentzian, gaussian, "
        "sech; for gain gaussian or sech - a Lorentzian's tails move the gain's zero some 10 meV below qw.dF, and the higher states' tails reach under the gain's peak: with a Lorentzian the peak depends on \"states\", 394 /cm with 2 against 304 with 4 in a 10 nm GaAs well - the Lumerical MQW solver keeps 2 conduction and 4 valence subbands, \"states\": 2 -, and the log warns past 10 %; qw.alphaTEfar, qw.alphaTMfar what the transitions more than 5 half widths above add by their tails), \"dlinewidth\" (its growth with the field across the wells, eV per V/m: qw.Fw, qw.linewidth), "
        "\"excitons\": true (each transition's 1s exciton - \"excitonmodel\" two, the default: e^(-√(ρ² + γ²(ze - zh)²)/λ), "
        "Khramtsov et al.'s exact GaAs/AlGaAs binding to 1.2 %, their measured radiative decay to 4 %; or bastard, γ 0, its "
        "line weaker in wide wells - a field weakens it -, and the continuum's 2D Sommerfeld factor; or coupled: the "
        "subbands' pairs coupled in k, one Hamiltonian's bound states and continuum, each line of its pairs' amplitudes "
        "together - the 2s and up, the continuum's own enhancement, a dark pair's exciton (indirect, across a barrier) "
        "mixing with a bright one's, Fano lines: Khramtsov et al.'s exact binding to 0.5 % with 4 states, one pair's a "
        "real-space solution's to 0.02 % (the variational lines 22 % too strong for one pair), its line stronger the more "
        "subbands (14 nm: 30 µeV of radiative decay with 6 states, measured 36.6); the lowest 12 pairs of each kind of hole "
        "(k·p 4x4 and 6x6: 16, the heavy and light holes' mixing along k in the attraction too - each spinor component in "
        "its own angular channel of the exciton's J_z, the light's J 3/2 and 1/2 -, in the axial approximation; not 8x8's; "
        "\"excitonsize\" (1200) the unknowns at most, past it the continuum coarser and a warning); \"epsr\" its "
        "permittivity, else the wells' material's; none with carriers), \"continuum\": \"bound\" (the transitions of states "
        "confined by their own well's barriers - in a field too - and the barriers' bulk absorption over their thickness, not "
        "the box's states above them; over \"fade\" (0.1[eV]) above the barriers' gap the wells' steps fade into their own "
        "bulk absorption: past it the bulk's alone, the same in any field, and Δn between fields the same whatever the "
        "window's top past it), \"density\" (carriers in the wells: gain), \"nr\"} makes each photon energy a "
        "solution: qw.alphaTE, qw.alphaTM (1/m: unit 1/cm), qw.gTE, qw.gTM, qw.Fc, qw.Fv, qw.dF, qw.Lw; qw.dnTE, qw.dnTM (the "
        "index the window's absorption makes, Kramers-Kronig: between two fields Δn; qw.dnTEtail, qw.dnTMtail what the "
        "absorption above the window would add were it its top's; warned when the top absorbs short of the fade's end); "
        "with carriers qw.rsp (spontaneous emission per volume, time and energy: 1/(s cm³ eV)), qw.Rsp, qw.gspTE, qw.gspTM "
        "(the Lumerical g_sp); with excitons qw.Eb, qw.Ex, qw.aX, qw.gX (the e1-hh1 exciton's binding, line, radius and γ). Each "
        "transition's reduced mass is of its states' own in-plane masses (the inverse mass averaged over each |ψ|²); the "
        "physics' \"T\" moves the compounds' gaps (Varshni) and the carriers' kT.\n"
        "Your own PDE: \"pde\" (tag c by default) - ea ∂²u/∂t² + da ∂u/∂t + ∇·Γ = F; \"variables\": \"u\" or \"u, v\" (each "
        "with ux, uy, and c.u, c.ux; along a line us; of the second order in time their rates ut), \"unit\"; \"space\": \"2d\" "
        "(on the mesh, about an axis too) or \"1d\" (an ODE along a line: \"axis\" x or y, \"at\", \"elements\"). Features: "
        "coefficient (the coefficient form: c - or \"diffusion\": \"anisotropic\" with cxx, cxy, cyx, cyy -, a, f, ea, da, "
        "\"alpha\", \"beta\", \"gamma\" as [x, y]: Γ = -c∇u - αu + γ, F = f - β·∇u - au) or general (Gx, Gy, F, ea, da) - "
        "any expressions of x, y, t, the variables, their gradients, other fields (nonlinear: Newton's method); several "
        "variables, one item each split by ';' (\"f\": \"1; -v\"); init (u0, ut0); dirichlet (\"r\": u = r; along a line where "
        "it meets the boundaries chosen), flux (g, q: -n·Γ = g - q u), zeroflux (the default). Steps stationary, transient, "
        "and \"eigenvalue\" {\"count\": 6, \"shift\": 0}: -λ da u + ∇·Γ = F, each eigenvalue a solution with c.lambda; "
        "c.iterations Newton's.\n"
        "Expressions: numbers (1.5e-3, Qucs's 10u 2.2k, 3mm, 1GHz), units in brackets (3[mm], 20[degC], W/(m*K)), + - * / ^, "
        "functions (sin, exp, sqrt, min, max, if(c,a,b), interp(x, x0, y0, x1, y1, ...) through points, neps(e1, e2) and "
        "keps(e1, e2) the index and extinction of a permittivity...), constants with their units (%CONSTANTS% - q0*semi.R "
        "is a current's density, 1.602e-19*semi.R a plain number's: give the constant, not its value), the parameters. In the "
        "geometry and the mesh a plain number is in the component's unit and parameters are converted to it (L = 2[mm] "
        "is 2 in mm). A property's plain number is in its SI unit. Materials and sources may use x, y and fields (T, V, "
        "es.normE, ec.Qrh...); a material's n and kappa lambda0 - the library's of the wavelength, each checked against the "
        "measured spectra of the refractiveindex.info database: silicon (Green's, Li's) and germanium (Nunley's, Burnett's) n and "
        "κ; every zinc blende III-V and alloy Afromowitz's oscillator of its binaries at its gap and x, y (an alloy's bowed as "
        "half its gap; its ends its binaries' own; its gap broadened 20 meV: finite at it and on above it - InGaAsP Adachi's, "
        "its edge broadened 50 meV), its lattice's term in the infrared, κ its direct gap's edge above it (nought below; an "
        "alloy's of its binaries over µ^1.5 Ep); of T a compound's (\"compound\", at its material's T) its oscillator with "
        "its gap and E0 moved by the gap's shift - its dndT that derivative (the Thermo-optic option takes it); the library's "
        "entries' n at 300 K, their T the Thermo-optic option's measured dn/dT. SiGe silicon's and germanium's mixed (from 1.9 "
        "µm). The II-VIs, GaN, the oxides, nitrides and their films (ALD alumina, sputtered hafnia, PECVD nitride: n and κ), "
        "the crystals, water, the metals; nrange where each holds (a III-V's from 0.2 eV above its gap, mostly-indirect ones' "
        "from 0.15 eV below their direct gap) - a mode or wave solve warns outside it, fem_describe what=material notes it; a "
        "formula that fails past its range (a Sellmeier's pole) held at its end there. A "
        "wave feature's Direct-gap absorption and quantum wells' absorption take the place of a material's κ (the same edge), "
        "not added to it. A gate's or Schottky contact's metal beside it its work function phi.\n"
        "Selections (\"selection\"): {\"all\": true}, {\"numbers\": [1, 3]}, {\"objects\": [\"air\"]} (domains in them), "
        "{\"only\": [\"substrate\"]} (domains whose smallest object it is), {\"of\": [\"trace\"], \"side\": \"bottom\"} "
        "(boundaries on an object's edges, those facing down), {\"between\": [[\"a\"], [\"b\"]]}, {\"exterior\": true}, "
        "{\"interior\": true}, {\"adjacent\": {domain rule}}, {\"box\": [x0, y0, x1, y1]}, {\"named\": \"sel\"}; any with "
        "\"except\": {rule}. An array's name (no object of its own) names all its copies, row_1, row_2... (its input object's "
        "used up by it: named, the array said). Numbers change "
        "when the geometry does: rules do not.\n"
        "Results: after solving, variables at a point (x, y, t, V, T, es.Ex, es.normE, es.Dx, es.We, ec.Jx, ec.normJ, ec.Qrh, "
        "ht.qx, ht.normq, solid.u, solid.v, solid.disp, solid.sx, solid.mises, mf.Az, mf.Bx, mf.normB, mf.Hx, mf.Jz, mf.normJ, "
        "mf.Qrh, mf.Wm, mf.mur...; about an axis r, z, solid.sr, solid.sphi, mf.Aphi, mf.Br, mf.Bz, mf.psi; in the frequency "
        "domain the real part, and _im the imaginary: mf.Az_im, mf.Bx_im; freq) and globals (es.C11, es.C_1_2, es.Q_1, es.V_1, "
        "es.W, ec.G11, ec.R, ec.I_1, ec.P, ht.Tmax, ht.Tmin, ht.P, ht.Rth, solid.dmax, solid.Rx, solid.Ry, solid.W, mf.L_1, "
        "mf.R_1, mf.V_1, mf.Phi_1, mf.L11, mf.R_1_2, mf.W, mf.P). A terminal named 1 at 1 V in turn gives the capacitance (es) "
        "or conductance (ec) matrix; coils at 1 A in turn the inductance (impedance) matrix (mf). A parameter of a plain name "
        "(t, T, h) keeps it: time is then 'time'.")
        .replace(QLatin1String("%CONSTANTS%"), constantsText());
}

/// A 3D model's file, beside the plane's (fem_describe what=format of a 3D
/// model): one paragraph, its solids, selections, mesh and results.
QString formatText3D()
{
    return QStringLiteral(
        "A 3D model (.qfem3d, Multiphysics 3D's) is the same JSON, its \"format\" \"qucs-s multiphysics 3d 1\" and its "
        "component's \"space\" \"3D\". Its geometry is of solids along z: \"box\" (\"position\" x, y of its \"base\" corner or "
        "center, \"size\" its width and depth, \"z\" its bottom, \"height\", \"rotation\" about z), \"cylinder\" (\"center\", "
        "\"radius\", \"z\", \"height\"), \"extrude\" (a sketch of the plan's features - rectangle, circle, polygon, import... - "
        "drawn up from \"z\" through \"height\", each object it ends with a solid of its name) and \"stack\" (\"stack\" rows of "
        "name, layout layer, z and thickness in µm, a layout's \"file\" and \"cell\"), \"solidimport\" (closed solids of an "
        "STL or OBJ \"file\", its \"unit\" mm, m, cm, um, in or model, moved by \"dx\", \"dy\", \"dz\": each cut into slabs, a "
        "prismatic one exactly, any other into \"slices\"); \"union\", \"difference\" and "
        "\"intersection\" of solids, \"form union\" last; where solids meet, the overlap is a domain of its own. Selections at the "
        "levels domain, boundary (a face: a floor, normal along z, or a wall), edge and point: {\"of\": [\"blk1\"], \"side\": "
        "\"top\"} - top, bottom, left, right, front (-y), back; the faces of every domain inside blk1, solids nested in it too, "
        "unless \"own\": true (blk1's own domains alone: a shell's floor its annulus, not the floors of a core inside it) -, "
        "{\"only\": [...]}, {\"numbers\": [...]}, {\"box\": ...}. Its "
        "mesh: the plan's triangles (\"size\", mesh/size) drawn up as prisms in layers, \"mesh/zdistribution\" (\"count\" prisms "
        "across its domains' height; every layer has the plan's triangles, a small object's fine ones through all the layers - a "
        "small air box, layers growing away from it, or an iterative solve keep it in hand). Physics: heat, electrostatics, currents, laminar flow (\"flow\": u, v, w "
        "and p on quadratic prisms, by LU; Initial Values' w0, a moving Wall's ww, an Inlet's w0, a Volume Force's Fz, a Fan's \"dirz\"; "
        "spf.Fz_<tag>, spf.vortx/y/z, spf.vort; heat's Fluid its \"uz\") and solid mechanics (\"solid\": u, v, w on "
        "order 2 prisms by default; Prescribed Displacement's z and w0, Boundary Load's Fz, Body Load's fz, a user's \"rho\") with "
        "their features, as a 2D model's - a solid's harmonic response in a \"frequency\" step (\"solid/damping\": \"kind\" loss, "
        "\"eta\", or rayleigh, \"alphadM\", \"betadK\"; solid.u_im, v_im, w_im, solid.disp its amplitude, solid.misespeak "
        "its von Mises' peak over a cycle, solid.Rx_im; a plotgroup3d's \"phasemode\" fixed - \"phase\" in degrees - or largest: "
        "the solid drawn as Re(û e^{jφ})), its modes in an "
        "\"eigenfrequency\" step (\"count\", \"fshift\" in Hz, \"prestress\": true - solved at rest first, its stress stiffening "
        "them, after a large solve its tangent there; solid.freq, solid.omega2 - below 0 buckled, said), and \"large\": true on the solid - large deformation (\"hyperelastic\": svk or neohookean; Green-Lagrange strain, its stress "
        "Cauchy's, "
        "loads dead; Newton's method in load steps); \"solid/contact\" on faces (frictionless, a \"penalty\" factor, a \"search\" "
        "distance; solid.Fn, solid.gapmin); a Linear Elastic Material's \"plastic\": true (J2, \"sigmay\", \"Et\"; solid.epeq); a study's \"stationary\" and \"transient\" steps and a \"sweep\". At a point x, y, z, T, "
        "V, ht.qz, es.Ez, ec.Jz, solid.w, solid.mises, solid.sxz, mf.Bz, mf.normB, mf.Hx...; globals as a 2D model's (solid.dmax, solid.W, solid.Rz, "
        "mf.W, mf.L_<coil>, mf.Fy_<coil>). Magnetic fields (\"magnetic\") at rest: A on edge elements; \"magnetic/force\" on domains "
        "(\"name\"; Maxwell's stress, weighted: mf.Fx_<name>, mf.Tz_<name> about x0, y0, z0, mf.T_<name> along ax, ay, az); in a \"transient\" "
        "step its eddy currents where it conducts, and a multi coil's field even where nothing does (its voltage R I + dΦ/dt; with a B-H curve "
        "solved at rest at each time, R I alone, said) (a coil's I0 or V0 of t; mf.I_<coil>, mf.V_<coil>, mf.P now); a multi coil's \"sigmaw\" and "
        "\"fill\" (its wire's resistance in mf.R_<coil> and its voltage); a B-H curve in a \"frequency\" step by its effective µ; External Current Density's "
        "Jex, Jey, Jez (ec.Jx: a currents physics'), a Coil's \"ec\" and \"terminal\" (its J N I0 / I_ec times ec.J), Magnetization's "
        "dx, dy, dz, Magnetic Potential's A0x, A0y, A0z, Ampère's Law's µr tensor or B-H curve. In a \"frequency\" step, eddy "
        "currents: Ampère's Law's sigma (or its material's; a single conductor's coil takes its currents physics') and murIm (µr'', a "
        "core's losses); a single conductor fed at its currents physics' terminal, its ground the way back, its \"role\" current "
        "(I0), voltage (V0), floating or grounded; turns as at rest; mf.R_<coil>, mf.L_<coil>, mf.Z_<coil>, mf.Q_<coil>, the "
        "impedance matrix mf.R_<i>_<j>, mf.L_<i>_<j> (its \"sweep\"), mf.P, mf.Pm, at a point mf.Jz, mf.Jz_im, mf.Ez, mf.Qrh (a heat "
        "source), mf.Bx_im...; its \"solver\" iterative: GMRES with an auxiliary space preconditioner (less memory than the direct "
        "solve's factors, more time); a touchstone export of it (\"optics\": [\"mf\"]); more than three frequencies swept fast by default (the "
        "step's \"fastsweep\": fast or exact, \"sweeptolerance\" 1e-4: a few solved, the rest on their solutions). RF structures "
        "(\"rf3\", Electromagnetic Waves, RF; tag rf) at each frequency of a \"frequency\" step - their physics alone in it: E on edge elements "
        "(\"order\" 2 or 1), the geometry's outside metal by default; \"rf3/lumpedport\" (\"name\", \"direction\" auto - up, its faces "
        "walls - or +z, -z, +x..., \"z0\" 50[Ohm], \"excite\") across a gap between conductors, \"rf3/port\" (a waveguide port on the "
        "outside: \"name\", \"modes\" 1, 2... by index, \"absorbed\" 5; its cut's metal domains holes, \"portacross\" 12 elements "
        "across each of its rectangles), \"rf3/metal\" (perfect conductors' domains), \"rf3/pec\" (a sheet), \"rf3/pmc\", "
        "\"rf3/impedance\" (\"sigma\", \"mur\": a good conductor's surface, both sides of a face inside), \"rf3/scattering\", "
        "\"rf3/lumpedelement\" (\"direction\", \"kind\" series or parallel, \"R\", \"L\", \"C\"), \"rf3/pml\" (\"reflection\"); "
        "materials' epsilonr, tand, sigma, mur; its \"sweep\" fast (\"sweeptolerance\" 1e-4) or exact; rf.S21, rf.S21dB, rf.S21_arg, "
        "rf.S21_im, rf.Zin1, rf.VSWR1, rf.Z11 (every port lumped), rf.L (the first fed port's power lost), rf.neff_<port>_<mode>; at a "
        "point rf.normE, rf.Ex...; a touchstone export (# Hz S RI R z0). Semiconductors (\"semiconductor\") "
        "by the box method on order-1 prisms, Newton's method from equilibrium - all of the 2D solver's but its 1D line, the process "
        "flow's doping, Schrödinger-Poisson and lasing: its material model (mobilities constant, Caughey and Thomas, Masetti, Arora, "
        "Dorkel and Leturcq, Klaassen, Yamaguchi or an expression; Lombardi's or Shirahata's surface scattering; saturation by the "
        "force along each current, the field or the carriers' temperature (hot carriers), transferred electrons; Fermi-Dirac; band gap "
        "narrowing; incomplete ionization; Hall factors), heterojunctions abrupt, thermionic, tunnelling or graded, doping uniform, a box "
        "(its 3D zmin, zmax), an implant (its surface at z) or an expression of x, y, z, SRH (Fossum's lifetimes, trap-assisted "
        "tunnelling), Auger, direct recombination, generation (of t too, its photon energy Eph), optical generation from a full-wave "
        "solve (\"mode\" the waves3 tag, a Wavelength Domain step before), impact ionization (its driving field, its integrals semi.In, "
        "Ip), band-to-band tunnelling, stimulated recombination, Metal (ohmic), Schottky and Gate Contacts (a gate on an insulator's face; "
        "a contact's circuit: Rs, RL, Cp, a bias tee), surface charge, interface traps, polarization charge (c along x, y or z), surface "
        "recombination, Fowler-Nordheim tunnelling (semi.Ifn), a magnetic field Bx, By, Bz (the Hall effect), a lattice temperature TL "
        "(ht.T: semi.H its heat source); at rest, in time, and small-signal in a \"frequency\" step (semi.G_<k>_<l>, semi.C_<k>_<l>; "
        "\"noise\": semi.Sn_<contact>, Fshot_; lit, Hop_); semi.V, n, p, Ec, Efn, Jz, R, H, Tn; semi.I_<contact>, semi.Q_<contact>. Results: \"plotgroup3d\" (\"clip\" x, y or z at \"clipat\") of \"surface\" (the boundaries coloured), "
        "\"slice\", \"isosurface\", \"arrowvolume\", \"streamline\" (x, y, z: the field; \"positioning\" boundary - its \"selection\" - or line \"start\" \"end\", "
        "\"count\", \"direction\", \"by\" magnitude, expression or single), \"meshplot\" and \"deformation\" (x, y, z: the group's plots drawn moved); "
        "derived values \"global\", \"integral\", \"average\", "
        "\"maximum\" and \"minimum\" (\"level\" domain, boundary or edge) and \"pointeval\" (\"coordinates3\" rows of x, y, z); "
        "exports \"vtu\" (ParaView) and \"fieldexport\" (\"zrange\", \"nz\" its z). A geometry feature (Form Union not) or "
        "a material may carry \"visibility\": \"hidden\" (not drawn), \"frame\" (its edges alone) or \"transparent\" (its faces "
        "see-through, what is inside seen through them), as \"enabled\" is "
        "carried - the view's alone: nothing built, meshed or solved reads it; fem_edit set 'visibility' changes it.");
}

/// A property of a kind as fem_describe's format lists it, a line each -
/// "Eg: Band gap Eg [eV] = 1.12[eV]; when source=user" -, not an object of
/// named fields: a group's kinds were two thirds JSON's names and marks
/// (semi's 194 properties 34 thousand characters, 22 so). \a names says a
/// list of names (an RF 2.5D port's returns) as that, not as objects.
QString propertyLine(const PropertyDef& p, bool names = false)
{
    // (As PropertyDef::Kind has them, in its order.)
    static const char* kindNames[] = {"expression", "pair", "text", "choice", "bool", "integer", "selection", "objects",
                                      "points", "physics", "study", "rows", "terminal", "file", "time or frequency",
                                      "sweep point", "dataset", "node tag", "colour: #rrggbb or a name; empty, the view's"};
    const int ki = int(p.kind);
    QString line = p.key + QStringLiteral(": ") + p.label;
    if (!p.unit.isEmpty()) line += QStringLiteral(" [%1]").arg(p.unit);
    if (names && p.kind == PropertyDef::Objects) line += QStringLiteral(" (names: a list of texts)");
    else if (p.kind != PropertyDef::Expression && p.kind != PropertyDef::Choice)
        line += QStringLiteral(" (%1)").arg(ki >= 0 && ki < int(std::size(kindNames)) ? QString::fromLatin1(kindNames[ki]) : QStringLiteral("value"));
    const QJsonValue d = p.defaultValue;
    const bool emptyList = d.isArray() && d.toArray().isEmpty();
    if (!d.isUndefined() && !(d.isString() && d.toString().isEmpty()) && !emptyList) {
        line += QStringLiteral(" = ")
                + (d.isString() ? d.toString()
                   : d.isBool() ? (d.toBool() ? QStringLiteral("true") : QStringLiteral("false"))
                   : d.isDouble() ? formatNumber(d.toDouble(), 15)
                   : QString::fromUtf8(d.isArray() ? QJsonDocument(d.toArray()).toJson(QJsonDocument::Compact)
                                                   : QJsonDocument(d.toObject()).toJson(QJsonDocument::Compact)));
    }
    if (!p.choices.isEmpty()) line += QStringLiteral("; one of ") + p.choices.join(QStringLiteral(", "));
    if (p.kind == PropertyDef::Rows && !p.choiceLabels.isEmpty()) line += QStringLiteral("; columns ") + p.choiceLabels.join(QStringLiteral(", "));
    if (!p.showIf.isEmpty()) line += QStringLiteral("; when ") + p.showIf;
    if (p.spatial) line += QStringLiteral("; may use x, y, fields");
    return line;
}

/// An RF 2.5D model's file (fem_describe what=format of one): its layout,
/// its numbers, and how its ports and terminals return - a paragraph each.
QString formatTextRf25()
{
    return QStringLiteral(
        "An RF 2.5D model (.qrf25) is JSON: {\"format\": \"qucs-s rf 2.5d 1\", \"tree\": {\"type\": \"rf_model\", "
        "\"children\": [...]}}. Each node has its \"type\", a \"tag\" of its own (how the tools name it), a \"label\" - its "
        "name, which the layer map, the vias and the ports call a layer by, and a port's returns a terminal or port by -, "
        "\"enabled\" false to leave it out, \"properties\" (those set; the rest are their defaults) and \"children\". The tree's "
        "parts are fixed: rf_parameters, rf_stack, rf_layout (with rf_layer_map, rf_processing and rf_cutout), rf_ports, rf_mesh, "
        "rf_study, rf_results (with rf_current_density) and rf_exports; rf_analyses is added after rf_study. rf25_edit adds, sets "
        "and removes nodes, each one step of Undo.\n"
        "A number is an expression in SI, its unit in brackets, of the parameters' names: \"20[um]\", \"10[GHz]\", "
        "\"w/2\". A place - a port's or a terminal's x and y - is the layout's coordinate in metres: \"30[um]\".\n"
        "rf_stack's children are its layers from the bottom up: rf_ground (\"kind\" perfect, metal, impedance or open; a "
        "metal or impedance one's loss in the full-wave solve too with \"fullwave_loss\" true), "
        "rf_substrate, rf_dielectric, rf_metal (its label its name), rf_via (\"from\" and \"to\" metals, or \"ground\") and "
        "rf_cover. rf_layout names its GDSII or OASIS \"file\" (beside the model) and \"cell\"; rf_layer_map's \"rows\" are "
        "[layer, datatype, stack layer]. rf_cutout holds rf_region nodes, the part of the layout to solve: \"shape\" "
        "rectangle (corners x0, y0 and x1, y1), polygon (\"points\", rows of [x, y]) or circle (x, y, \"radius\"); "
        "\"action\" keep (the rest of the layout masked) or remove (what is inside taken out); \"layers\" the stack layers "
        "it cuts, apart by commas (empty: every one). Shapes across a region's edge are cut along it before the processing; "
        "rf_cutout's \"apply\" false solves the whole layout.\n"
        "Geometry the parameters drive: rf_layout may hold rf_shapes, whose rf_shape nodes are shapes of the model's own beside "
        "the file's - \"layer\" a metal or a via (or a dielectric or the substrate where it ends), \"shape\" rectangle (\"x\", "
        "\"y\" of its lower left corner, or its centre with \"anchor\" centre; \"width\", \"height\"), polygon (\"points\"), "
        "path (\"points\", \"path_width\", \"ends\" flush, round or extended) or via (\"x\", \"y\", \"size\") - every number an "
        "expression of the parameters (\"L\", \"w/2\"); a model of these alone needs no layout file. rf_dimension moves the "
        "corners of the file's shapes on its \"layer\" inside its box (\"x0\", \"y0\", \"x1\", \"y1\") toward its \"direction\" "
        "(+x, -x, +y, -y, or angle with \"angle\" in degrees) by its \"offset\" (\"w - 50[um]\"): a line widened, a stub made "
        "longer. rf25_draw with \"parametric\": true draws rf_shape nodes.\n"
        "rf_analyses holds rf_sweep (\"parameters\": rows [parameter, from, to, points, spacing lin or log, list \"1[um], 2[um]\"], "
        "one or two; \"combine\" crossed or paired; \"quantities\": rows [expression, over last, min, max, at, or min_at and max_at (where its min or max falls, Hz), from, to, at] - two of one expression named by how each is read; "
        "\"parallel\") and rf_optimization (the multiphysics optimization's properties - method, maxiter, tol, seed, variables "
        "[parameter, start, min, max, type LIN_DOUBLE (the default), LOG_DOUBLE, LIN_INT, LOG_INT or a series of preferred values E3, E6, E12, E24, "
        "E48, E96, E192, active yes or no], variation... - with \"objectives\" rows [expression, kind MIN, MAX, TARGET, "
        "LE, GE, EQ or MON, value, weight, over worst, last, min, max, at, min_at or max_at, from, to, at]); rf25_sweep and rf25_optimize run them. "
        "Their expressions read a solution's values and the parameters: a full wave's S21_dB, S21_mag, S21_deg, S21_re, S21_im, "
        "Z21_re, Z21_im, Z21_mag, GD21 (s), VSWR1 (each pair also S2_1); a quasi-static solve's C11 (F), a uniform line's Z0, "
        "eps_eff, R, L, G, C per metre and alpha_dB (Z0_2... of its other nets), a loop's Lloop and Rloop; f.\n"
        "rf_ports holds the ports, in the order of the S matrix - rf_edge_port on a conductor's face (\"conductor\", x, y, "
        "\"facing\") and rf_internal_port over the cells of a metal (\"to\", x, y, \"width\", \"height\"; 0 x 0 the one cell "
        "under the point) - and what they return through. An edge port's \"return\" is ground, beside (the conductors "
        "either side of it on its edge's line, tied) or terminals; an internal port's from (its \"from\" metal, or ground, "
        "under it) or terminals. A port whose \"return\" is terminals returns through those its \"returns\" names, a list "
        "of texts: [\"T1\", \"T2\"], each an rf_terminal or another port. An rf_terminal is the cells of a \"metal\" under a "
        "rectangle about its x, y (\"width\", \"height\"; 0 x 0 the one cell under it) or, with \"face\" auto, +x, -x, +y or "
        "-y, the face of the conductor at its point, as an edge port's; it drives nothing by itself and is no port of the S "
        "matrix. A port named among another's returns is in series with it: its cells are that one's return, and it a "
        "port of its own. A port's returns are tied - one voltage, the solve sharing the current out between them as a "
        "probe's ground tips do: rf25_solve gives each one's share -, wherever they are and on whichever metal; it is a "
        "source between its own cells and theirs, with no path up to them (its reference plane at those cells, a probe's "
        "own loop not in it), wants no ground plane, and is not calibrated (\"calibrate\" false: de-embed it after the "
        "solve, or move its plane along a given line). A return on its own conductor is a source across that conductor - a "
        "shorted line, a stub to ground, a loop - and is said; on its own cells or next to them it is refused, as are a "
        "terminal on no cell or on another port's cells, an empty list and ports that return through each other round a "
        "loop, by name. "
        "rf_return marks a conductor the lines return through: the quasi-static solve's, and a coplanar edge port's.\n"
        "rf_mesh: \"cells_across\", \"maximum\" (the largest cell), \"per_wavelength\", \"edges\", \"stretch\". rf_study: "
        "\"kind\" quasi_static or full_wave, \"from\", \"to\", \"points\", \"scale\" linear or log, \"matrix\", \"adaptive\" (true in "
        "a new model: the full wave's sweep from a rational fit through a few frequencies; false or absent, every point "
        "solved) and \"adaptive_tolerance\". rf_current_density says how the tab draws a full-wave solve's currents, and "
        "changes nothing else: \"drive\" wave or ampere, \"quantity\" magnitude (sqrt(|Jx|^2+|Jy|^2)), peak (over a cycle), instant (at \"phase\", degrees), x or y, "
        "\"scale\" db (over \"decades\") or linear, \"bands\" (0: continuous), \"interpolation\" flat, linear (between a cell's "
        "edges) or smooth (and between it and the cells beside it), \"smoothing\" (a Gaussian's sigma within the metal, not across a gap, "
        "\"10[um]\"), \"resolution\" (the samples' size; 0: chosen), \"arrows\" and \"arrows_across\". rf_exports: "
        "rf_touchstone and rf_circuit of a solution; rf_mp3d (\"file\", \"margin\": a .qfem3d of Multiphysics 3D and its .gds), "
        "rf_palace (\"file\", \"sides\" perfect or absorbing, \"margin\", \"air\", \"largest\", \"edges\", \"metals\" thick or sheets, \"order\", \"solver\" default or ams, "
        "\"adaptive_tolerance\": a project of Palace, its .json and its .msh, to run as it is), "
        "rf_gds and rf_dxf (\"file\") of the shapes, needing no solve (rf25_export 'node' writes one). A stack layer's node may "
        "carry \"visibility\" \"hidden\" or \"frame\" (beside \"properties\"): what the tab's view draws of it. rf25_hfss_export writes a model for HFSS™ 3D Layout, rf25_hfss_import makes one of a "
        "project, its control file or an exported script, and rf25_compare sets a solve beside a Touchstone file's S. "
        "rf25_stack_export and rf25_stack_import write and read the stack alone, as an HFSS™ 3D Layout XML stackup or an EMX "
        "process file; rf25_stack_export also draws it as a PDF of its cross-section.");
}

/// The RF 2.5D kinds, each with its properties as propertyLine() says them -
/// of \a group alone where it is given (its group, as port or stack, or a
/// kind's own type).
QJsonArray kindsRf25(const QString& group)
{
    QJsonArray kinds;
    for (const qucs_s::fem::NodeKind* k : qucs_s::rf25::nodeKinds()) {
        if (k->fixed && k->properties.isEmpty()) continue;
        if (!group.isEmpty() && k->group != group && k->type != group) continue;
        QJsonArray props;
        for (const PropertyDef& p : k->properties) props.append(propertyLine(p, true));
        QJsonObject ko{{QStringLiteral("type"), k->type}, {QStringLiteral("title"), k->title}};
        if (!k->group.isEmpty()) ko.insert(QStringLiteral("group"), k->group);
        if (!props.isEmpty()) ko.insert(QStringLiteral("properties"), props);
        if (!k->children.isEmpty()) ko.insert(QStringLiteral("children"), QJsonArray::fromStringList(k->children));
        if (!k->help.isEmpty()) ko.insert(QStringLiteral("help"), k->help);
        kinds.append(ko);
    }
    return kinds;
}

} // namespace

namespace {

/// Why what acts on 2D models alone refuses the 3D model \a name:
/// Multiphysics 3D's (it was "not a multiphysics model").
QString notA2DModel(const QString& name)
{
    return QObject::tr("%1 is a 3D multiphysics model (.qfem3d), Multiphysics 3D's: this acts on 2D models (.qfem) alone.").arg(name);
}

/// Whether fem_model's new makes a 3D model: 'space' 3D, a 3D 'model' (its
/// format's or its component's space), or a .qfem3d 'path'.
bool newIs3D(const QJsonObject& args)
{
    const QJsonObject mo = args.value(QLatin1String("model")).toObject();
    const QJsonObject first = mo.value(QStringLiteral("components")).toArray().first().toObject();
    return args.value(QLatin1String("space")).toString() == QLatin1String("3D")
           || args.value(QLatin1String("path")).toString().trimmed().endsWith(QLatin1String(".qfem3d"), Qt::CaseInsensitive)
           || mo.value(QStringLiteral("format")).toString().contains(QLatin1String(" 3d ")) || first.value(QStringLiteral("space")).toString() == QLatin1String("3D");
}

/// A model just made: nothing to undo, and unsaved until save() has written it.
/// (A stack cleared counts as saved: with no file yet, the model went without a
/// question as its tab or Qucs-S was closed, or another document opened.)
void nothingToUndoYetUnsaved(QUndoStack* steps)
{
    steps->clear();
    steps->resetClean();
}

} // namespace

MultiphysicsDoc* QucsControl::femDocument(const QJsonObject& args, QString* error)
{
    const QString given = args.value(QLatin1String("path")).toString().trimmed();
    if (!given.isEmpty()) {
        QucsDoc* doc = document(QJsonObject{{QStringLiteral("path"), given}}, error);
        if (doc == nullptr) {
            const QString file = absolute(given);
            if (!QFileInfo(file).isFile()) {
                *error = tr("There is no model %1.").arg(QDir::toNativeSeparators(file));
                return nullptr;
            }
            if (QucsApp::isMultiphysics3DFile(file)) {
                *error = notA2DModel(QFileInfo(file).fileName());
                return nullptr;
            }
            if (!QucsApp::isMultiphysicsFile(file)) {
                *error = tr("%1 is not a multiphysics model (.qfem).").arg(QFileInfo(file).fileName());
                return nullptr;
            }
            misc::ErrorCapture said;
            if (!a_app->gotoPage(file)) {
                *error = tr("%1 could not be opened: %2").arg(QDir::toNativeSeparators(file), said.errors().join(QLatin1Char(' ')));
                return nullptr;
            }
            doc = document(QJsonObject{{QStringLiteral("path"), file}}, error);
        }
        auto* model = dynamic_cast<MultiphysicsDoc*>(doc);
        if (model == nullptr && doc != nullptr)
            *error = QucsApp::isMultiphysics3DDocument(QucsApp::documentWidget(doc)) ? notA2DModel(titleOf(doc))
                                                                                     : tr("%1 is not a multiphysics model.").arg(titleOf(doc));
        if (model != nullptr) a_lastModel = model;
        return model;
    }
    if (a_app->DocumentTab->count() > 0)
        if (auto* model = qobject_cast<MultiphysicsDoc*>(a_app->DocumentTab->currentWidget())) {
            a_lastModel = model;
            return model;
        }
    QList<MultiphysicsDoc*> open;
    for (QucsDoc* doc : a_app->allDocuments())
        if (auto* m = dynamic_cast<MultiphysicsDoc*>(doc)) open << m;
    if (open.size() == 1) return a_lastModel = open.first();
    // A plot group's display in front (<model>_<tag>.dpl beside it): its model.
    if (a_app->DocumentTab->count() > 0)
        if (auto* front = dynamic_cast<QucsDoc*>(a_app->DocumentTab->currentWidget()); front && front->getDocName().endsWith(QLatin1String(".dpl")))
            for (MultiphysicsDoc* m : open) {
                if (m->getDocName().isEmpty()) continue;
                const QFileInfo fi(m->getDocName());
                for (const FNode& g : m->model().results().children)
                    if (QFileInfo(front->getDocName()) == QFileInfo(fi.absoluteDir().filePath(fi.completeBaseName() + QLatin1Char('_') + g.tag + QStringLiteral(".dpl"))))
                        return a_lastModel = m;
            }
    // Else the one a tool last acted on (solved, plotted...), still open.
    if (a_lastModel && open.contains(a_lastModel.data())) return a_lastModel.data();
    QStringList names;
    for (MultiphysicsDoc* m : open) names << (m->getDocName().isEmpty() ? tr("(not saved)") : QFileInfo(m->getDocName()).fileName());
    *error = open.isEmpty() ? tr("No multiphysics model is open: fem_model opens or makes one.")
                            : tr("%1 models are open: which? ('path': %2)").arg(open.size()).arg(names.join(QLatin1String(", ")));
    return nullptr;
}

QJsonObject QucsControl::femDescribe(const QJsonObject& args)
{
    const QString what = args.value(QLatin1String("what")).toString(QStringLiteral("model"));
    if (what == QLatin1String("material")) {
        // A material's properties along one variable: a library entry (the
        // user's too), else a material of the model open (its tag or name).
        const QString name = args.value(QLatin1String("material")).toString().trimmed();
        if (name.isEmpty()) return errorResult(tr("'material': a library entry (fem_describe what=format lists them) or a material of the model"));
        std::optional<FNode> node;
        std::shared_ptr<ParameterScope> parameters;
        if (const std::optional<MaterialEntry> e = findMaterial(name, MultiphysicsPanel::userMaterials())) {
            node = materialNode(Model::blank(), *e);
            parameters = evaluateParameters(Model::blank());
        } else {
            // (A model's: a 2D one's or a 3D one's.)
            QString error;
            const Model* model = nullptr;
            if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) model = &three->model();
            else if (MultiphysicsDoc* doc = error.isEmpty() ? femDocument(args, &error) : nullptr) model = &doc->model();
            if (model == nullptr) return errorResult(tr("The library has no material %1, and %2").arg(name, error));
            for (const FNode& m : model->materials().children)
                if (m.tag == name || m.name().compare(name, Qt::CaseInsensitive) == 0) node = m;
            if (!node) return errorResult(tr("Neither the library nor the model has a material %1.").arg(name));
            parameters = evaluateParameters(*model);
        }
        MaterialSweep sweep;
        sweep.variable = args.value(QLatin1String("vs")).toString(QStringLiteral("T"));
        // (Each variable's range when not given, and its unit.)
        struct Default {
            const char* name;
            double from, to;
            bool log;
            Dim dim;
        };
        const Default defaults[] = {{"T", 200, 500, false, Dim::temperature()}, {"N", 1e20, 1e26, true, Dim::of(-3)},
                                    {"x", 0, 1, false, Dim()},                    {"lambda", 0.4e-6, 2e-6, false, Dim::length()},
                                    {"F", 1e6, 1e8, true, Dim::of(1, 1, -3, -1)}};
        const Default* d = nullptr;
        for (const Default& c : defaults)
            if (sweep.variable == QLatin1String(c.name)) d = &c;
        if (!d) return errorResult(tr("'vs' is T, N, x, lambda or F"));
        auto quantity = [&](const char* key, double otherwise, const Dim& dim, QString* why) {
            const QJsonValue v = args.value(QLatin1String(key));
            if (v.isUndefined() || v.isNull()) return otherwise;
            const QString t = v.isDouble() ? formatNumber(v.toDouble(), 15) : v.toString();
            const std::optional<double> x = evaluateConstant(t, parameters->scope, dim, why);
            return x ? *x : std::numeric_limits<double>::quiet_NaN();
        };
        QString why;
        sweep.from = quantity("from", d->from, d->dim, &why);
        sweep.to = quantity("to", d->to, d->dim, &why);
        sweep.log = args.value(QLatin1String("log")).toBool(d->log);
        sweep.points = args.value(QLatin1String("points")).toInt(51);
        sweep.T = quantity("T", 300, Dim::temperature(), &why);
        sweep.N = quantity("N", 0, Dim::of(-3), &why);
        sweep.lambda = quantity("lambda", 1.55e-6, Dim::length(), &why);
        sweep.F = quantity("F", 0, Dim::of(1, 1, -3, -1), &why);
        sweep.x = quantity("x", std::numeric_limits<double>::quiet_NaN(), Dim(), &why);
        sweep.y = quantity("y", std::numeric_limits<double>::quiet_NaN(), Dim(), &why);
        if (!why.isEmpty()) return errorResult(why);
        QStringList keys;
        for (const QJsonValue& k : args.value(QLatin1String("properties")).toArray()) keys << k.toString();
        const MaterialCurves curves = materialCurves(*node, keys, sweep, parameters->scope);
        if (!curves.error.isEmpty()) return errorResult(curves.error);
        auto list = [](const std::vector<double>& v) {
            QJsonArray a;
            for (double x : v) a.append(std::isfinite(x) ? QJsonValue(formatNumber(x, 6).toDouble()) : QJsonValue());
            return a;
        };
        QJsonArray properties;
        for (const MaterialCurve& c : curves.curves) {
            QJsonObject p{{QStringLiteral("key"), c.key}, {QStringLiteral("label"), c.label}, {QStringLiteral("unit"), c.unit},
                          {QStringLiteral("values"), list(c.values)}};
            // (A crystal's along one of its axes.)
            if (c.axis >= 0) p.insert(QStringLiteral("axis"), QStringLiteral("x%1").arg(c.axis + 1));
            properties.append(p);
        }
        QJsonObject out{{QStringLiteral("material"), node->name()},
                        {QStringLiteral("variable"), curves.variable},
                        {QStringLiteral("unit"), curves.unit},
                        {QStringLiteral("at"), list(curves.at)},
                        {QStringLiteral("properties"), properties}};
        if (!curves.notes.isEmpty()) out.insert(QStringLiteral("notes"), QJsonArray::fromStringList(curves.notes));
        return jsonResult(out);
    }
    if (what == QLatin1String("format")) {
        // The kinds of node, each with its properties - a 3D model's alone
        // where one is named, in front, or 'space' says 3D; an RF 2.5D
        // model's, its own table, where 'space' says RF 2.5D or one (.qrf25)
        // is named or in front.
        QString none;
        const QString space = args.value(QLatin1String("space")).toString();
        {
            const QString path = args.value(QLatin1String("path")).toString().trimmed();
            QucsDoc* named = path.isEmpty() ? nullptr : document(QJsonObject{{QStringLiteral("path"), path}}, &none);
            const bool rf25 = space == QLatin1String("RF 2.5D")
                              || (space.isEmpty()
                                  && (path.endsWith(QLatin1String(".qrf25"), Qt::CaseInsensitive) || dynamic_cast<RF25Doc*>(named) != nullptr
                                      || (path.isEmpty() && dynamic_cast<RF25Doc*>(a_app->getDoc()) != nullptr)));
            if (rf25) {
                const QString group = args.value(QLatin1String("group")).toString();
                QJsonObject out{{QStringLiteral("kinds"), kindsRf25(group)},
                                {QStringLiteral("properties as"),
                                 tr("key: label [unit] (its kind, where no expression or choice) = default; one of its choices; "
                                    "columns of rows; when it is shown (another property's value)")}};
                if (args.value(QLatin1String("text")).toString() != QLatin1String("none")) out.insert(QStringLiteral("format"), formatTextRf25());
                return jsonResult(out);
            }
        }
        const bool three = space == QLatin1String("3D") || (space.isEmpty() && fem3DocumentFor(args, &none) != nullptr);
        QJsonArray kinds;
        const QString group = args.value(QLatin1String("group")).toString();
        // (An Extrude's sketch: the plan's kinds, in a 3D model too.)
        QSet<QString> sketch;
        for (const NodeKind* k : nodeKinds())
            if (three && (k->spaces & Spaces::ThreeD) && k->type == QLatin1String("extrude"))
                for (const QString& c : k->children) sketch.insert(c);
        for (const NodeKind* k : nodeKinds()) {
            if (k->fixed && k->properties.isEmpty()) continue;
            if (three && !(k->spaces & Spaces::ThreeD) && !sketch.contains(k->type)) continue;
            if (!group.isEmpty() && k->group != group && k->type != group && !k->type.startsWith(group + QLatin1Char('/'))) continue;
            QJsonArray props;
            for (const PropertyDef& p : k->properties) {
                if (three && !(p.spaces & Spaces::ThreeD)) continue;
                props.append(propertyLine(p));
            }
            QJsonObject ko{{QStringLiteral("type"), k->type}, {QStringLiteral("title"), k->title}};
            if (!k->group.isEmpty()) ko.insert(QStringLiteral("group"), k->group);
            if (k->selection != Level::None) ko.insert(QStringLiteral("selects"), levelName(k->selection));
            if (!props.isEmpty()) ko.insert(QStringLiteral("properties"), props);
            if (!k->children.isEmpty()) ko.insert(QStringLiteral("children"), QJsonArray::fromStringList(k->children));
            // (A 3D model's own kinds - a .qfem3d's, Multiphysics 3D's - said so,
            // and in a 3D model's an Extrude's sketch.)
            if (!(k->spaces & Spaces::TwoD)) ko.insert(QStringLiteral("space"), QStringLiteral("3D"));
            else if (three && !(k->spaces & Spaces::ThreeD)) ko.insert(QStringLiteral("space"), QStringLiteral("an Extrude's sketch (the plan's)"));
            if (!k->help.isEmpty()) ko.insert(QStringLiteral("help"), k->help);
            kinds.append(ko);
        }
        // (A long text - an index of the wavelength, a metal's permittivity -
        // said by its length: fem_describe what=material gives its values.)
        QJsonArray materials;
        for (const MaterialEntry& e : builtinMaterials()) {
            QJsonObject properties = e.properties;
            for (auto it = properties.begin(); it != properties.end(); ++it)
                if (it.value().isString() && it.value().toString().size() > 160)
                    it.value() = tr("an expression of %1 characters (fem_describe what=material plots it)").arg(it.value().toString().size());
            materials.append(QJsonObject{{QStringLiteral("name"), e.name}, {QStringLiteral("category"), e.category}, {QStringLiteral("properties"), properties}});
        }
        // The text: all of it; of a group, its paragraphs that name the group,
        // its kinds or their tags ("text": "all" all the same, "none" none).
        const QString textWanted = args.value(QLatin1String("text")).toString();
        QString text = formatText();
        if (three) text.prepend(formatText3D() + QLatin1Char('\n'));
        QString textNote;
        if (textWanted == QLatin1String("none")) {
            textNote = tr("the format's text left out ('text' none)");
            text.clear();
        } else if (!group.isEmpty() && textWanted != QLatin1String("all")) {
            QStringList words = {group};
            for (const NodeKind* k : nodeKinds()) {
                if (k->fixed && k->properties.isEmpty()) continue;
                if (k->group != group && k->type != group && !k->type.startsWith(group + QLatin1Char('/'))) continue;
                words << k->type << k->type.section(QLatin1Char('/'), -1);
                if (!k->prefix.isEmpty() && k->group == QLatin1String("physics")) words << k->prefix;
            }
            words.removeDuplicates();
            QStringList escaped;
            for (const QString& w : words) escaped << QRegularExpression::escape(w);
            // (Quoted, as a file writes it - "lineparams" -, or a tag.)
            const QRegularExpression named(QStringLiteral("\"(%1)\"|\\btag (%1)\\b|\\b(%1)\\.").arg(escaped.join(QLatin1Char('|'))));
            const QStringList paragraphs = text.split(QLatin1Char('\n'));
            QStringList kept;
            for (const QString& p : paragraphs)
                if (named.match(p).hasMatch()) kept << p;
            textNote = tr("of the format's text the %1 of %2 paragraphs that name %3 or its kinds ('text' all: the whole, %4 characters)")
                           .arg(kept.size())
                           .arg(paragraphs.size())
                           .arg(group)
                           .arg(text.size());
            text = kept.join(QLatin1Char('\n'));
        }
        QJsonObject out{{QStringLiteral("kinds"), kinds},
                        {QStringLiteral("properties as"),
                         tr("key: label [unit] (its kind, where no expression or choice) = default; one of its choices; columns of "
                            "rows; when it is shown (another property's value); may use x, y, fields (an expression over space)")}};
        if (!text.isEmpty()) out.insert(QStringLiteral("format"), text);
        // (The library's materials: with a group not of materials, left out.)
        QStringList notes;
        if (!textNote.isEmpty()) notes << textNote;
        if (group.isEmpty() || group.startsWith(QLatin1String("material"))) out.insert(QStringLiteral("materials"), materials);
        else notes << tr("the library's materials left out (group material lists them)");
        if (!notes.isEmpty()) out.insert(QStringLiteral("note"), notes.join(QStringLiteral("; ")));
        return jsonResult(out);
    }
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) return fem3Describe(three, args);
    if (!error.isEmpty()) return errorResult(error);
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return errorResult(error);
    const Model& m = doc->model();
    if (what == QLatin1String("geometry")) {
        // (A process flow's not waited for.)
        QString pending;
        const GeometryBuild* built = doc->geometryWithoutWaiting(&pending);
        if (!built) return errorResult(tr("The geometry is %1.").arg(pending));
        const GeometryBuild& g = *built;
        if (!g.topology) return errorResult(tr("The geometry has not been built."));
        QJsonObject o = topologyJson(*g.topology, std::clamp(args.value(QLatin1String("max")).toInt(100), 1, 5000));
        if (!g.ok()) o.insert(QStringLiteral("error"), g.errors.value(g.failedAt));
        if (args.contains(QLatin1String("selection"))) {
            const Level level = levelOf(args.value(QLatin1String("level")).toString(QStringLiteral("domain")));
            QString why;
            const QVector<int> picked = resolveSelection(*g.topology, m, level, args.value(QLatin1String("selection")).toObject(), &why);
            o.insert(QStringLiteral("selection picks"), numbers(picked));
            if (!why.isEmpty()) o.insert(QStringLiteral("selection problem"), why);
        }
        return jsonResult(o);
    }
    if (what == QLatin1String("variables")) {
        QJsonArray vars, globals;
        const std::shared_ptr<Solution> sol = doc->solution(args.value(QLatin1String("study")).toString());
        const QList<Variable> list = sol ? sol->variables() : modelVariables(m);
        for (const Variable& v : list)
            vars.append(QJsonObject{{QStringLiteral("name"), v.name}, {QStringLiteral("unit"), dimName(v.dim)}, {QStringLiteral("is"), v.description}});
        if (sol)
            for (const Variable& v : sol->globals())
                globals.append(QJsonObject{{QStringLiteral("name"), v.name},
                                           {QStringLiteral("value"), sol->globalText(v.name)},
                                           {QStringLiteral("is"), v.description}});
        QJsonObject o{{QStringLiteral("at a point"), vars}};
        if (sol) o.insert(QStringLiteral("globals"), globals);
        else o.insert(QStringLiteral("globals"), tr("none until the study is solved (fem_solve)"));
        return jsonResult(o);
    }
    // The model: its tree, its parameters' values, what is built.
    const int depth = std::clamp(args.value(QLatin1String("depth")).toInt(8), 1, 16);
    QJsonObject o{{QStringLiteral("file"), doc->getDocName().isEmpty() ? tr("(not saved yet)") : QDir::toNativeSeparators(doc->getDocName())},
                  {QStringLiteral("tree"), nodeJson(m.root, depth)}};
    if (doc->getDocChanged()) o.insert(QStringLiteral("unsaved"), true);
    if (!doc->readNotes().isEmpty()) o.insert(QStringLiteral("read with notes"), doc->readNotes());
    const std::shared_ptr<ParameterScope> ps = doc->parameters();
    QJsonArray params;
    for (const Model::Parameter& p : m.parameters()) {
        QJsonObject po{{QStringLiteral("name"), p.name}, {QStringLiteral("expression"), p.expression}};
        if (ps->errors.contains(p.name)) po.insert(QStringLiteral("error"), ps->errors.value(p.name));
        else if (ps->values.contains(p.name)) po.insert(QStringLiteral("value"), formatQuantity(ps->values.value(p.name), ps->dims.value(p.name)));
        params.append(po);
    }
    o.insert(QStringLiteral("parameters"), params);
    // (A process flow's not waited for - fem_describe waited out its whole
    // build, and after a stop built it all again.)
    QString pending;
    if (const GeometryBuild* built = doc->geometryWithoutWaiting(&pending); !built) {
        o.insert(QStringLiteral("geometry"), pending);
    } else {
        const GeometryBuild& g = *built;
        if (g.topology)
            o.insert(QStringLiteral("geometry"), QJsonObject{{QStringLiteral("domains"), int(g.topology->domains.size())},
                                                             {QStringLiteral("boundaries"), int(g.topology->boundaries.size())},
                                                             {QStringLiteral("points"), int(g.topology->points.size())},
                                                             {QStringLiteral("objects"), QJsonArray::fromStringList(g.topology->objectNames)}});
        if (!g.ok()) o.insert(QStringLiteral("geometry error"), tr("%1: %2").arg(g.failedAt, g.errors.value(g.failedAt)));
    }
    if (doc->mesh() && !doc->meshStale())
        o.insert(QStringLiteral("mesh"), tr("%1 triangles, smallest angle %2°").arg(doc->mesh()->triangles.size()).arg(doc->mesh()->minAngle, 0, 'f', 1));
    QJsonArray studies;
    for (const FNode* s : m.studies()) {
        QJsonObject so{{QStringLiteral("tag"), s->tag},
                       {QStringLiteral("name"), s->name()},
                       {QStringLiteral("solved"), doc->solution(s->tag) != nullptr},
                       {QStringLiteral("changed since"), doc->solutionStale(s->tag)}};
        // (A sweep stopped before its last point: its points before kept.)
        if (const std::shared_ptr<SolutionSet> set = doc->solutions(s->tag); set && !set->stopped.isEmpty())
            so.insert(QStringLiteral("stopped"), set->stopped);
        // (Its solve's log, its last lines: what a solve in the background
        // said, read back after.)
        if (const auto solved = doc->solution(s->tag); solved && !solved->log.isEmpty()) {
            QJsonArray log;
            const qsizetype from = std::max<qsizetype>(0, solved->log.size() - 60);
            if (from > 0) log.append(tr("(%1 lines before these)").arg(from));
            for (qsizetype i = from; i < solved->log.size(); ++i) log.append(solved->log.at(i));
            so.insert(QStringLiteral("log"), log);
        }
        studies.append(so);
    }
    o.insert(QStringLiteral("studies"), studies);
    // (Each optimization: what it last found - fem_optimize action=result has the rest.)
    QJsonArray optimizations;
    for (const FNode* n : optimizationNodes(m)) {
        QJsonObject so{{QStringLiteral("tag"), n->tag}, {QStringLiteral("name"), n->name()}};
        if (doc->optimizing() == n->tag) so.insert(QStringLiteral("running"), true);
        if (const std::optional<OptimizationResult> r = doc->optimizationResult(n->tag)) {
            if (!r->error.isEmpty()) so.insert(QStringLiteral("could not be run"), r->error);
            else {
                so.insert(QStringLiteral("status"), r->status);
                so.insert(QStringLiteral("summary"), r->summary);
            }
            if (doc->optimizationStale(n->tag)) so.insert(QStringLiteral("changed since"), true);
        } else {
            so.insert(QStringLiteral("status"), tr("not run yet"));
        }
        optimizations.append(so);
    }
    if (!optimizations.isEmpty()) o.insert(QStringLiteral("optimizations"), optimizations);
    // (Each mesh convergence check: its verdict - fem_converge action=result has the rest.)
    QJsonArray convergences;
    for (const FNode* n : convergenceNodes(m)) {
        QJsonObject so{{QStringLiteral("tag"), n->tag}, {QStringLiteral("name"), n->name()}};
        if (doc->converging() == n->tag) so.insert(QStringLiteral("running"), true);
        if (const std::optional<ConvergenceResult> r = doc->convergenceResult(n->tag)) {
            if (!r->error.isEmpty()) so.insert(QStringLiteral("could not be run"), r->error);
            else {
                so.insert(QStringLiteral("status"), r->status);
                so.insert(QStringLiteral("summary"), r->summary);
            }
            if (doc->convergenceStale(n->tag)) so.insert(QStringLiteral("changed since"), true);
        } else {
            so.insert(QStringLiteral("status"), tr("not run yet"));
        }
        convergences.append(so);
    }
    if (!convergences.isEmpty()) o.insert(QStringLiteral("convergences"), convergences);
    // (Building or solving: how far - the APD's review: "Solving Stationary"
    // alone for 42 minutes.)
    if (doc->isBusy()) o.insert(QStringLiteral("at work"), doc->jobProgress());
    if (!doc->lastError().isEmpty()) o.insert(QStringLiteral("last error"), doc->lastError());
    return jsonResult(o);
}

QStringList QucsControl::femFilesWritten(const QString& tool, const QJsonObject& args) const
{
    const QString action = args.value(QLatin1String("action")).toString();
    const QString given = args.value(QLatin1String("path")).toString().trimmed();
    const auto qfem = [](QString file, bool three) {
        if (three) return file.endsWith(QLatin1String(".qfem3d"), Qt::CaseInsensitive) ? file : file + QStringLiteral(".qfem3d");
        return QucsApp::isMultiphysicsFile(file) ? file : file + QStringLiteral(".qfem");
    };
    // The model named, or each it may be (femDocument(): the one in front,
    // else one of those open) - a 2D one's or a 3D one's.
    struct Open {
        QString file;
        const Model* model;
        bool three;
    };
    const auto of = [](QucsDoc* d) -> std::optional<Open> {
        if (auto* m = dynamic_cast<MultiphysicsDoc*>(d)) return Open{m->getDocName(), &m->model(), false};
        if (auto* m = dynamic_cast<Multiphysics3DDoc*>(d)) return Open{m->getDocName(), &m->model(), true};
        return std::nullopt;
    };
    QList<Open> models;
    QString none;
    if (!given.isEmpty()) {
        if (const auto m = of(document(QJsonObject{{QStringLiteral("path"), given}}, &none))) models << *m;
    } else {
        for (QucsDoc* doc : a_app->allDocuments())
            if (const auto m = of(doc)) models << *m;
        if (a_app->DocumentTab->count() > 0)
            if (const auto front = of(dynamic_cast<QucsDoc*>(a_app->DocumentTab->currentWidget()))) models = {*front};
    }
    QStringList files;
    if (tool == QLatin1String("fem_model")) {
        const QString as = args.value(QLatin1String("as")).toString().trimmed();
        // (Saved: as the model saved is, 2D or 3D.)
        const bool three = models.isEmpty() ? given.endsWith(QLatin1String(".qfem3d"), Qt::CaseInsensitive) : models.first().three;
        if (action == QLatin1String("new") && !given.isEmpty()) files << qfem(absolute(given), newIs3D(args));
        else if (action == QLatin1String("import") && !given.isEmpty()) {
            const QString to = args.value(QLatin1String("to")).toString().trimmed();
            const QString source = absolute(given);
            files << (to.isEmpty() ? QFileInfo(source).dir().filePath(QFileInfo(source).completeBaseName() + QStringLiteral(".qfem")) : absolute(to));
        } else if (action == QLatin1String("save")) {
            if (!as.isEmpty()) files << qfem(absolute(as), three);
            else if (!given.isEmpty() && models.isEmpty()) files << qfem(absolute(given), three);   // (the untitled model saved as it)
            else
                for (const Open& m : std::as_const(models))
                    if (!m.file.isEmpty()) files << m.file;
        }
        return files;
    }
    // fem_export: where its node says (relative: to the model's folder),
    // else beside the model; the clipboard writes nothing.
    if (args.value(QLatin1String("copy")).toBool()) return files;
    const QString tag = args.value(QLatin1String("export")).toString().trimmed();
    for (const Open& m : std::as_const(models)) {
        const FNode* n = m.model->find(tag);
        if (n == nullptr) continue;
        const QString folder = m.file.isEmpty() ? misc::cacheDir() + (m.three ? QStringLiteral("/multiphysics3d") : QStringLiteral("/multiphysics"))
                                                : QFileInfo(m.file).absolutePath();
        const QString file = n->text(QStringLiteral("file")).trimmed();
        if (file.isEmpty()) files << QDir(folder).filePath(QFileInfo(m.file).completeBaseName() + QLatin1Char('_') + tag);
        else files << (QFileInfo(file).isRelative() ? QDir::cleanPath(QDir(folder).filePath(file)) : QDir::cleanPath(file));
    }
    return files;
}

namespace {

/// The properties of \a node and its children that their kind has not,
/// each as "the node has no x (it has ...)". A model given as JSON took
/// them in silence - a misspelt "pos" was written into the model, warned
/// about only by a solve, and fem_edit then refused to take out the name
/// that was there. A node of a kind Qucs-S does
/// not know is left alone (Model::fromJson says so itself), and a
/// material's library keys count as its own.
QStringList unknownPropertiesOf(const FNode& node)
{
    QStringList out;
    if (const NodeKind* k = node.kind()) {
        QStringList unknown;
        for (auto it = node.props.begin(); it != node.props.end(); ++it)
            if (!k->property(it.key()) && !(node.type == QLatin1String("material") && isMaterialKey(it.key()))) unknown << it.key();
        if (!unknown.isEmpty()) {
            QStringList keys;
            for (const PropertyDef& p : k->properties) keys << p.key;
            if (node.type == QLatin1String("material"))
                for (const QString& key : materialKeys())
                    if (!keys.contains(key)) keys << key;
            const QStringList near = nearNamesOf(unknown, keys);
            out << tr("%1 has no %2 (it has %3)%4")
                       .arg(node.name(), unknown.join(QStringLiteral(", ")), keys.join(QStringLiteral(", ")),
                            near.isEmpty() ? QString() : tr(" Meant %1?").arg(near.join(tr(" or "))));
        }
    }
    for (const FNode& child : node.children) out << unknownPropertiesOf(child);
    return out;
}

/// The keys of a model given as JSON (\a model) that Model::fromJson does
/// not read - at its top, in its component, in its results - each as "the
/// model has no x (it has ...)". They were dropped in silence: {"bogus": 1}
/// made a model, and a "space": "3D" put at the top, not in the component
/// where the 3D check reads it, made a 2D one.
QStringList unknownModelKeysOf(const QJsonObject& model)
{
    static const QStringList top{QStringLiteral("format"),     QStringLiteral("title"),      QStringLiteral("description"),
                                 QStringLiteral("parameters"), QStringLiteral("functions"),  QStringLiteral("components"),
                                 QStringLiteral("studies"),    QStringLiteral("optimizations"), QStringLiteral("convergences"),
                                 QStringLiteral("results")};
    static const QStringList component{QStringLiteral("tag"),       QStringLiteral("label"),      QStringLiteral("unit"),
                                       QStringLiteral("thickness"), QStringLiteral("space"),      QStringLiteral("selections"),
                                       QStringLiteral("geometry"),  QStringLiteral("materials"),  QStringLiteral("physics"),
                                       QStringLiteral("mesh")};
    static const QStringList results{QStringLiteral("plots"), QStringLiteral("derived"), QStringLiteral("exports")};
    QStringList out;
    // (\a passed: keys said otherwise, not as unknown.)
    // (\a has: "the model has no", "its results have no".)
    const auto check = [&out](const QJsonObject& o, const QStringList& keys, const QString& has, const QStringList& passed = {}) {
        QStringList unknown;
        for (auto it = o.begin(); it != o.end(); ++it)
            if (!keys.contains(it.key()) && !passed.contains(it.key())) unknown << it.key();
        if (unknown.isEmpty()) return;
        const QStringList near = nearNamesOf(unknown, keys);
        out << QObject::tr("%1 %2%3 (its keys: %4)")
                   .arg(has, unknown.join(QStringLiteral(", ")),
                        near.isEmpty() ? QString() : QObject::tr(" - meant %1?").arg(near.join(QObject::tr(" or "))),
                        keys.join(QStringLiteral(", ")));
    };
    // (A component's own keys put at the top: said where they go, below.)
    QStringList ownsComponent = component;
    ownsComponent.removeAll(QStringLiteral("tag"));
    check(model, top, QObject::tr("the model has no"), ownsComponent);
    for (const QString& key : component)
        if (key != QLatin1String("tag") && model.contains(key))
            out << QObject::tr("%1 is its component's: \"components\": [{\"%1\": ...}]%2")
                       .arg(key, key == QLatin1String("space") ? QObject::tr(" (2D or axisymmetric here; a 3D model is Multiphysics 3D's)")
                                                                : QString());
    const QJsonArray components = model.value(QLatin1String("components")).toArray();
    for (const QJsonValue& c : components) check(c.toObject(), component, QObject::tr("its component has no"));
    check(model.value(QLatin1String("results")).toObject(), results, QObject::tr("its results have no"));
    return out;
}

} // namespace

QJsonObject QucsControl::femModel(const QJsonObject& args)
{
    const QString action = args.value(QLatin1String("action")).toString();
    const QString given = args.value(QLatin1String("path")).toString().trimmed();
    // A 3D model's (Multiphysics 3D's): one made as 3D ('space' 3D, a 3D
    // 'model', a .qfem3d), a .qfem3d opened, or one saved or set.
    {
        bool three = false;
        if (action == QLatin1String("new")) {
            three = newIs3D(args);
        } else if (action == QLatin1String("open")) {
            QString none;
            three = given.endsWith(QLatin1String(".qfem3d"), Qt::CaseInsensitive)
                    || dynamic_cast<Multiphysics3DDoc*>(document(QJsonObject{{QStringLiteral("path"), given}}, &none)) != nullptr;
        }
        if (three) return fem3Model(args, nullptr);
        if (action == QLatin1String("save") || action == QLatin1String("set")) {
            QString error;
            if (Multiphysics3DDoc* d = fem3DocumentFor(args, &error)) return fem3Model(args, d);
            if (!error.isEmpty()) return errorResult(error);
            // (Saved as a file not yet there: the model in front, a 3D one.)
            QString none;
            if (action == QLatin1String("save") && !given.isEmpty() && !document(QJsonObject{{QStringLiteral("path"), given}}, &none))
                if (Multiphysics3DDoc* front = fem3DocumentFor(QJsonObject(), &none)) return fem3Model(args, front);
        }
    }
    // A file open in a tab that 'new' or 'import' writes over ('replace'):
    // that tab takes the new model - one tab of the file, the tools on it
    // (a second tab of it, the tools found the first: its old model solved,
    // nothing said); its changes not saved are not thrown away.
    auto tabOf = [this](const QString& file, MultiphysicsDoc** open) -> QString {
        *open = nullptr;
        for (QucsDoc* other : a_app->allDocuments())
            if (!other->getDocName().isEmpty() && sameFile(other->getDocName(), file)) {
                *open = dynamic_cast<MultiphysicsDoc*>(other);
                if (*open == nullptr) return tr("%1 is open: another kind of document's file.").arg(QDir::toNativeSeparators(file));
                if ((*open)->getDocChanged())
                    return tr("%1 is open, its changes not saved: save or close it first ('replace' does not throw them away).")
                        .arg(QDir::toNativeSeparators(file));
            }
        return QString();
    };
    if (action == QLatin1String("new")) {
        std::optional<Model> m;
        if (args.contains(QLatin1String("model"))) {
            QString why;
            if (const QStringList unknown = unknownModelKeysOf(args.value(QLatin1String("model")).toObject()); !unknown.isEmpty())
                return errorResult(tr("'model': %1. Nothing was made (fem_describe what=format gives a model's form).")
                                       .arg(unknown.join(QStringLiteral("; "))));
            m = Model::fromJson(QJsonDocument(args.value(QLatin1String("model")).toObject()).toJson(), &why);
            if (!m) return errorResult(tr("'model': %1").arg(why));
            if (const QStringList unknown = unknownPropertiesOf(m->root); !unknown.isEmpty())
                return errorResult(tr("'model': %1 Nothing was made (fem_describe what=format lists what each kind of node takes).")
                                       .arg(unknown.join(QStringLiteral("; "))));
            // A 3D model is Multiphysics 3D's, in a .qfem3d of its own: the
            // 2D tab refuses one read from a file, and one given here too
            // (else a 2D tab held it, built it as a plan and saved a .qfem
            // that tab will not read again). One given as 3D is made in a
            // Multiphysics 3D tab before this (newIs3D).
            if (m->is3D())
                return errorResult(tr("'model' is a 3D model (its format or its space): it is made in a Multiphysics 3D tab, as a "
                                      ".qfem3d, never a 2D one's. Nothing was made."));
        }
        QString file;
        MultiphysicsDoc* open = nullptr;
        QStringList notes;
        if (!given.isEmpty()) {
            file = absolute(given);
            if (!QucsApp::isMultiphysicsFile(file)) file += QStringLiteral(".qfem");
            if (QFileInfo::exists(file) && !args.value(QLatin1String("replace")).toBool())
                return errorResult(tr("%1 is there already ('replace' writes over it).").arg(QDir::toNativeSeparators(file)));
            if (const QString no = unaskedWrite(file); !no.isEmpty()) return errorResult(no);
            const QString busy = tabOf(file, &open);
            if (!busy.isEmpty()) return errorResult(busy);
            // A relative path whose first folder is one of the workspace's,
            // not the open project's: it went into the project all the same
            // (the project first) - said.
            const QString project = QDir::cleanPath(QucsSettings.QucsWorkDir.absolutePath());
            const QString workspace = QDir::cleanPath(QucsSettings.qucsWorkspaceDir.absolutePath());
            const QString first = QDir::fromNativeSeparators(given).section(QLatin1Char('/'), 0, 0);
            if (!QFileInfo(given).isAbsolute() && given.contains(QRegularExpression(QStringLiteral("[/\\\\]"))) && project != workspace
                && file.startsWith(project + QLatin1Char('/')) && QFileInfo(QDir(workspace).filePath(first)).isDir()
                && !QFileInfo(QDir(project).filePath(first)).isDir())
                notes << tr("%1 is a folder of the workspace, but a relative path is taken in the open project %2 first: written to %3 "
                            "(the workspace's: %4)")
                             .arg(first, QFileInfo(project).fileName(), QDir::toNativeSeparators(file),
                                  QDir::toNativeSeparators(QDir(workspace).filePath(QDir::fromNativeSeparators(given))));
            // (Its folder made if it is not there.)
            const QString folder = QFileInfo(file).absolutePath();
            if (!QFileInfo(folder).isDir()) {
                if (!QDir().mkpath(folder))
                    return errorResult(tr("The folder %1 cannot be made: the model is not written.").arg(QDir::toNativeSeparators(folder)));
                notes << tr("the folder %1 made").arg(QDir::toNativeSeparators(folder));
            }
        }
        MultiphysicsDoc* doc = open ? open : a_app->newMultiphysicsModel();
        if (open) a_app->DocumentTab->setCurrentWidget(open);
        if (m || open) {
            doc->setModel(m ? *m : Model::blank(), tr("Model"));
            nothingToUndoYetUnsaved(doc->undoStack());
        }
        if (!file.isEmpty()) {
            doc->setName(file);
            if (doc->save() != 0) {
                // (Not left open, unsaved, in the file's name: a tab of its
                // own made for it closed.)
                if (!open) {
                    doc->setDocChanged(false);
                    a_app->slotFileClose(a_app->DocumentTab->indexOf(QucsApp::documentWidget(doc)));
                }
                return errorResult(tr("%1 cannot be written.").arg(QDir::toNativeSeparators(file)));
            }
            a_app->titleDocumentTab(doc);
        }
        // (A process flow's in the background, not waited for.)
        const QString why = doc->geometryAfterChange();
        // (Its title: what names it to the other tools - 'path' - while it has
        // no file.)
        QJsonObject out{{QStringLiteral("file"), doc->getDocName().isEmpty() ? tr("(not saved yet)") : QDir::toNativeSeparators(doc->getDocName())},
                        {QStringLiteral("title"), titleOf(doc)},
                        {QStringLiteral("geometry"), why.isEmpty() ? tr("built") : why}};
        if (!notes.isEmpty()) out.insert(QStringLiteral("note"), notes.join(QStringLiteral("; ")));
        if (const QStringList sweeps = sweepProblems(doc->model()); !sweeps.isEmpty()) out.insert(QStringLiteral("check"), QJsonArray::fromStringList(sweeps));
        return jsonResult(out);
    }
    if (action == QLatin1String("materials")) {
        // Into My Materials (the user's library): a library file's, or a
        // Lumerical project's materials - an .ldev's database, an .lms's or
        // .fsp's optical ones.
        if (given.isEmpty()) return errorResult(tr("'path': a library (.json) or a Lumerical project (.ldev, .lms, .fsp)."));
        const QString source = absolute(given);
        QString why;
        QStringList notes;
        const QList<MaterialEntry> taken = source.endsWith(QLatin1String(".json"), Qt::CaseInsensitive) ? readMaterials(source, &why)
                                                                                                        : qucs_s::fem::lumericalMaterials(source, &why, &notes);
        if (taken.isEmpty()) return errorResult(why.isEmpty() ? tr("%1 has no materials").arg(given) : why);
        QList<MaterialEntry> mine = MultiphysicsPanel::userMaterials();
        QJsonArray names;
        for (const MaterialEntry& e : taken) {
            mine.erase(std::remove_if(mine.begin(), mine.end(), [&](const MaterialEntry& x) { return x.name == e.name; }), mine.end());
            mine << e;
            names.append(e.name);
        }
        QDir().mkpath(QFileInfo(MultiphysicsPanel::userMaterialsFile()).absolutePath());
        if (!writeMaterials(MultiphysicsPanel::userMaterialsFile(), mine, &why)) return errorResult(why);
        QJsonObject out{{QStringLiteral("materials"), names}, {QStringLiteral("library"), MultiphysicsPanel::userMaterialsFile()}};
        if (!notes.isEmpty()) out.insert(QStringLiteral("read"), QJsonArray::fromStringList(notes));
        return jsonResult(out);
    }
    if (action == QLatin1String("import")) {
        // A Lumerical project (.ldev, .lms) or script (.lsf) made a model:
        // written beside it (or to 'to'), opened - what was read and how it
        // was taken said.
        if (given.isEmpty()) return errorResult(tr("'path': the Lumerical project (.ldev, .lms) or script (.lsf)."));
        const QString source = absolute(given);
        const qucs_s::fem::LumericalImport imported = qucs_s::fem::importLumerical(source);
        if (!imported.error.isEmpty()) return errorResult(imported.error);
        QString why;
        std::optional<Model> m = Model::fromJson(QJsonDocument(imported.model).toJson(), &why);
        if (!m) return errorResult(tr("The model made of it does not read: %1").arg(why));
        const QString to = args.value(QLatin1String("to")).toString().trimmed();
        QString file = to.isEmpty() ? QFileInfo(source).dir().filePath(QFileInfo(source).completeBaseName() + QStringLiteral(".qfem")) : absolute(to);
        if (const QString no = unaskedWrite(file); !no.isEmpty()) return errorResult(no);
        if (!QucsApp::isMultiphysicsFile(file)) file += QStringLiteral(".qfem");
        if (QFileInfo::exists(file) && !args.value(QLatin1String("replace")).toBool())
            return errorResult(tr("%1 is there already ('replace' writes over it).").arg(QDir::toNativeSeparators(file)));
        MultiphysicsDoc* open = nullptr;
        if (const QString busy = tabOf(file, &open); !busy.isEmpty()) return errorResult(busy);
        // (Its folder made if it is not there.)
        if (!QDir().mkpath(QFileInfo(file).absolutePath()))
            return errorResult(tr("%1 cannot be made: the model is not written.").arg(QDir::toNativeSeparators(QFileInfo(file).absolutePath())));
        MultiphysicsDoc* doc = open ? open : a_app->newMultiphysicsModel();
        if (open) a_app->DocumentTab->setCurrentWidget(open);
        doc->setModel(*m, tr("Model"));
        nothingToUndoYetUnsaved(doc->undoStack());
        doc->setName(file);
        if (doc->save() != 0) {
            // (Not left open, unsaved, in the file's name: a later import or
            // write of it would meet this tab - one of its own made for it.)
            if (!open) {
                doc->setDocChanged(false);
                a_app->slotFileClose(a_app->DocumentTab->indexOf(QucsApp::documentWidget(doc)));
            }
            return errorResult(tr("%1 cannot be written.").arg(QDir::toNativeSeparators(file)));
        }
        a_app->titleDocumentTab(doc);
        const QString built = doc->geometryAfterChange();
        return jsonResult(QJsonObject{{QStringLiteral("file"), QDir::toNativeSeparators(file)},
                                      {QStringLiteral("read"), QJsonArray::fromStringList(imported.notes)},
                                      {QStringLiteral("geometry"), built.isEmpty() ? tr("built") : built}});
    }
    if (action == QLatin1String("open")) {
        QString error;
        MultiphysicsDoc* doc = femDocument(QJsonObject{{QStringLiteral("path"), given}}, &error);
        if (doc == nullptr) return errorResult(error);
        a_app->DocumentTab->setCurrentWidget(doc);
        return femDescribe(QJsonObject{{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("depth"), 3}});
    }
    QString error;
    if (action == QLatin1String("save")) {
        // Which model: the one 'path' names - an open model's file or title
        // (whichever is in front: another conversation's may be), a model's
        // file opened -, else the one in front; 'as' a file to save it as.
        // A 'path' that is no model's file and no file at all is taken as
        // 'as' was before it: the model in front saved as it - an untitled
        // one only, never one with a file of its own written elsewhere.
        QString as = args.value(QLatin1String("as")).toString().trimmed();
        MultiphysicsDoc* doc = nullptr;
        if (!given.isEmpty()) {
            QString none;
            if (!dynamic_cast<MultiphysicsDoc*>(document(QJsonObject{{QStringLiteral("path"), given}}, &none)) && as.isEmpty()) {
                QString file = absolute(given);
                if (!QucsApp::isMultiphysicsFile(file)) file += QStringLiteral(".qfem");
                if (!QFileInfo::exists(file)) {
                    doc = femDocument(QJsonObject(), &error);
                    if (doc == nullptr) return errorResult(error);
                    if (!doc->getDocName().isEmpty())
                        return errorResult(tr("No model is %1. The one in front is %2 - 'as' saves it under another file, 'path' names the "
                                              "model saved").arg(QDir::toNativeSeparators(file), titleOf(doc)));
                    as = file;
                }
            }
        }
        if (doc == nullptr) doc = femDocument(given.isEmpty() ? QJsonObject() : QJsonObject{{QStringLiteral("path"), given}}, &error);
        if (doc == nullptr) return errorResult(error);
        const QString was = titleOf(doc);
        QString file = doc->getDocName();
        if (!as.isEmpty()) {
            file = absolute(as);
            if (!QucsApp::isMultiphysicsFile(file)) file += QStringLiteral(".qfem");
            const bool own = !doc->getDocName().isEmpty() && sameFile(doc->getDocName(), file);
            if (!own && QFileInfo::exists(file) && !args.value(QLatin1String("replace")).toBool())
                return errorResult(tr("%1 is there already ('replace' writes over it).").arg(QDir::toNativeSeparators(file)));
            for (QucsDoc* other : a_app->allDocuments())
                if (other != doc && !other->getDocName().isEmpty() && sameFile(other->getDocName(), file))
                    return errorResult(tr("%1 is open: another document's file.").arg(QDir::toNativeSeparators(file)));
        }
        if (file.isEmpty()) return errorResult(tr("%1 has no file yet: give 'as'.").arg(was));
        if (const QString no = unaskedWrite(file); !no.isEmpty()) return errorResult(no);
        doc->setName(file);
        if (doc->save() != 0) return errorResult(tr("%1 cannot be written.").arg(QDir::toNativeSeparators(file)));
        a_app->titleDocumentTab(doc);
        return jsonResult(QJsonObject{{QStringLiteral("saved"), QDir::toNativeSeparators(file)}, {QStringLiteral("model"), was}});
    }
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (action == QLatin1String("set")) {
        if (doc == nullptr) return errorResult(error);
        QString why;
        if (const QStringList unknown = unknownModelKeysOf(args.value(QLatin1String("model")).toObject()); !unknown.isEmpty())
            return errorResult(tr("'model': %1. The model is unchanged (fem_describe what=format gives a model's form).")
                                   .arg(unknown.join(QStringLiteral("; "))));
        std::optional<Model> m = Model::fromJson(QJsonDocument(args.value(QLatin1String("model")).toObject()).toJson(), &why);
        if (!m) return errorResult(tr("'model': %1").arg(why));
        if (const QStringList unknown = unknownPropertiesOf(m->root); !unknown.isEmpty())
            return errorResult(tr("'model': %1 The model is unchanged (fem_describe what=format lists what each kind of node takes).")
                                   .arg(unknown.join(QStringLiteral("; "))));
        if (m->is3D())
            return errorResult(tr("'model' is a 3D model (its format or its space): a 2D tab's model is not replaced by one - "
                                  "fem_model new makes it in a Multiphysics 3D tab (.qfem3d). The model is unchanged."));
        doc->setModel(*m, tr("Model"));
        const QString built = doc->geometryAfterChange();
        QJsonObject o{{QStringLiteral("set"), tr("the whole model, one step of Undo")},
                      {QStringLiteral("geometry"), built.isEmpty() ? tr("built") : built}};
        if (!why.isEmpty()) o.insert(QStringLiteral("notes"), why);
        return jsonResult(o);
    }
    return errorResult(tr("'action' is new, open, save, set or import."));
}

QJsonObject QucsControl::femEdit(const QJsonObject& args)
{
    // A 2D model's, or a 3D one's (Multiphysics 3D's): its nodes changed
    // alike.
    QString error;
    Multiphysics3DDoc* three = fem3DocumentFor(args, &error);
    if (three == nullptr && !error.isEmpty()) return errorResult(error);
    MultiphysicsDoc* doc = three ? nullptr : femDocument(args, &error);
    if (three == nullptr && doc == nullptr) return errorResult(error);
    const std::shared_ptr<ParameterScope> scope = three ? three->parameters() : doc->parameters();
    const QString action = args.value(QLatin1String("action")).toString();
    Model m = three ? three->model() : doc->model();
    QJsonObject props = args.value(QLatin1String("props")).toObject();
    // What the 3D view draws of it (shown, hidden, frame): a node's own, as
    // 'enabled' is - taken among its props too, where it was first looked
    // for.
    QJsonValue visibilityArg = args.value(QLatin1String("visibility"));
    if (props.contains(QStringLiteral("visibility"))) {
        if (visibilityArg.isUndefined()) visibilityArg = props.value(QStringLiteral("visibility"));
        props.remove(QStringLiteral("visibility"));
    }
    QString visibility;
    if (!visibilityArg.isUndefined()) {
        const QString v = visibilityArg.toString().trimmed().toLower();
        if (visibilityArg.isNull() || v == QLatin1String("shown") || v == QLatin1String("show")) visibility = QString();
        else if (v == QLatin1String("hidden") || v == QLatin1String("hide")) visibility = QStringLiteral("hidden");
        else if (v == QLatin1String("frame") || v == QLatin1String("frame only") || v == QLatin1String("frameonly")
                 || v == QLatin1String("frame_only"))
            visibility = QStringLiteral("frame");
        else if (v == QLatin1String("transparent") || v == QLatin1String("see-through") || v == QLatin1String("seethrough"))
            visibility = QStringLiteral("transparent");
        else
            return errorResult(tr("'visibility' is shown, hidden, frame (its edges alone) or transparent (its faces see-through), not %1.")
                                   .arg(visibilityArg.toVariant().toString()));
        if (!three)
            return errorResult(tr("'visibility' is what a 3D model's view draws of a part (Multiphysics 3D's Visibility): a 2D model has "
                                  "none. The model is unchanged."));
    }
    // Node \a n's visibility, where one was given: a solid's feature (Form
    // Union not) or a material, as the tree's Hide takes.
    auto applyVisibility = [&](FNode& n) -> QString {
        if (visibilityArg.isUndefined()) return {};
        if (!Multiphysics3DDoc::canHide(m, n.tag))
            return tr("%1 is not drawn as a part of its own: 'visibility' is a geometry feature's (Form Union not) or a material's "
                      "under materials. The model is unchanged.").arg(n.name());
        n.visibility = visibility;
        return {};
    };
    // Properties set: only those its kind has (a material: and what a
    // library entry gives one - its semiconductor models' parameters too).
    // What was written that does not read as its unit would have it.
    QStringList checked;
    auto apply = [&](FNode& n) -> QString {
        const NodeKind* k = n.kind();
        for (auto it = props.begin(); it != props.end(); ++it) {
            // A property taken out (null) goes if the node has it, whether
            // its kind knows the name or not: one written into a model by
            // an older call - a misspelt "pos" - could not be taken out
            // again, since the check below refused the very name that was
            // there.
            if (it.value().isNull() && n.props.contains(it.key())) {
                n.props.remove(it.key());
                continue;
            }
            if (k && !k->property(it.key()) && !(n.type == QLatin1String("material") && isMaterialKey(it.key()))) {
                QStringList keys;
                for (const PropertyDef& p : k->properties) keys << p.key;
                if (n.type == QLatin1String("material"))
                    for (const QString& key : materialKeys())
                        if (!keys.contains(key)) keys << key;
                const QStringList near = nearNamesOf({it.key()}, keys);
                return tr("%1 has no property %2 (it has %3)%4")
                    .arg(k->title, it.key(), keys.join(QStringLiteral(", ")),
                         near.isEmpty() ? QString() : tr(" Meant %1?").arg(near.join(tr(" or "))));
            }
            if (it.value().isNull()) n.props.remove(it.key());
            else {
                QJsonValue v = it.value();
                if (it.key() == QLatin1String("selection") && v.isArray()) v = QJsonObject{{QStringLiteral("numbers"), v}};
                n.props.insert(it.key(), v);
                // A number implausible for the unit the property is in:
                // said here, where it is written, and not only when a
                // solve reads it. Said, not
                // refused: the value may name a parameter the model has
                // not got yet, and the solve refuses it in any case.
                const PropertyDef* def = k != nullptr ? k->property(it.key()) : nullptr;
                if (def != nullptr
                    && (def->kind == PropertyDef::Expression || def->kind == PropertyDef::Pair
                        || def->kind == PropertyDef::Points)) {
                    // One expression, a pair of them (a rectangle's 'size'
                    // is ["w", "h"]) or a list of pairs (a polygon's
                    // corners): every one of them is read.
                    QStringList written;
                    const std::function<void(const QJsonValue&)> gather = [&written, &gather](const QJsonValue& one) {
                        if (one.isString()) written << one.toString();
                        else if (one.isArray())
                            for (const QJsonValue& inner : one.toArray()) gather(inner);
                    };
                    gather(v);
                    // (A 3D plot's field: read with the solved physics'
                    // variables, ht.T and mf.Bx, as its plot reads it; not
                    // solved yet, none to read it by.)
                    const bool ofFields = def->spatial && three != nullptr && k->group == QLatin1String("plot");
                    const std::shared_ptr<const qucs_s::fem::Solution3> solved = ofFields ? three->solution() : nullptr;
                    for (const QString& text : std::as_const(written)) {
                        const Expression e = Expression::compile(text, solved ? solved->scope() : scope->scope);
                        if (ofFields && !solved) continue;
                        // A number that is no number: refused here, whatever
                        // the unit. A rectangle of 1e308 by 1e308, or of
                        // nan, was taken without a word and broke the
                        // geometry for every later call.
                        if (e.isValid() && e.isConstant() && !std::isfinite(e.constant()))
                            return tr("%1 is %2, which is no number: nothing of the model can be built from it")
                                .arg(it.key(), text.trimmed());
                        // A length has no scale to judge it by - the
                        // geometry's unit is the model's - but a number this
                        // far out is no length either.
                        if (e.isValid() && e.isConstant() && std::abs(e.constant()) > 1e12)
                            return tr("%1 is %2, which is beyond any geometry: give it in the model's own unit")
                                .arg(it.key(), text.trimmed());
                        // One that does not read at all: said at the edit,
                        // not only when something comes to read it. Said and
                        // not refused - it may name a parameter the model has
                        // not got yet, and the solve refuses it in any case.
                        if (!e.isValid())
                            checked << tr("%1: %2 does not read as an expression here (%3)").arg(it.key(), text.trimmed(), e.error());
                    }
                }
                // A colour that is none: said, and the view's colour drawn
                // (taken, as a file's would be read).
                if (def != nullptr && def->kind == PropertyDef::Color) {
                    const QString text = v.toString().trimmed();
                    if (!v.isString() || (!text.isEmpty() && !QColor::fromString(text).isValid()))
                        checked << tr("%1: '%2' is not a colour (#rrggbb or a name); the view's colour is drawn")
                                       .arg(it.key(), v.isString() ? text : QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact)));
                }
                if (def != nullptr && def->kind == PropertyDef::Expression && !def->unit.isEmpty()
                    && def->unit != QLatin1String("length") && def->unit != QLatin1String("angle") && v.isString())
                    if (const std::optional<qucs_s::fem::Unit> unit = qucs_s::fem::parseUnit(def->unit); unit) {
                        const Expression e = Expression::compile(v.toString(), scope->scope);
                        if (e.isValid() && e.isConstant() && e.dim().isNone())
                            if (const QString why = outsideItsScale(e.constant(), unit->dim); !why.isEmpty())
                                checked << tr("%1: %2").arg(it.key(), why);
                    }
            }
        }
        if (args.contains(QLatin1String("label"))) {
            const QString label = args.value(QLatin1String("label")).toString().trimmed();
            if (k && k->group == QLatin1String("geometry") && n.type != QLatin1String("form union")) {
                if (label.isEmpty()) return tr("a geometry object's name may not be empty");
                if (label != n.label && m.objectNames().contains(label)) return tr("there is an object %1 already").arg(label);
                const QString old = n.label;
                n.label = label;
                m.renameObject(old, label);
            } else {
                n.label = label;
            }
        }
        if (args.contains(QLatin1String("enabled"))) n.enabled = args.value(QLatin1String("enabled")).toBool();
        return {};
    };
    QString what;
    QJsonObject answer;
    if (action == QLatin1String("add")) {
        const QString parentName = args.value(QLatin1String("parent")).toString();
        FNode* parent = parentNamed(m, parentName);
        if (!parent) return errorResult(tr("There is no node %1 to add to.").arg(parentName));
        QString type = args.value(QLatin1String("type")).toString().trimmed();
        FNode node;
        if (type.startsWith(QLatin1String("material:")) || (type == QLatin1String("material") && args.contains(QLatin1String("library")))) {
            const QString name = type.startsWith(QLatin1String("material:")) ? type.mid(9) : args.value(QLatin1String("library")).toString();
            const std::optional<MaterialEntry> e = findMaterial(name, MultiphysicsPanel::userMaterials());
            if (!e) return errorResult(tr("The library has no material %1 (fem_describe what=format lists them).").arg(name));
            node = materialNode(m, *e);
            parent = &m.materials();
        } else {
            // A feature's short type under its physics: "terminal".
            if (!nodeKind(type) && nodeKind(parent->type + QLatin1Char('/') + type)) type = parent->type + QLatin1Char('/') + type;
            if (!nodeKind(type)) return errorResult(tr("%1 is not a kind of node (fem_describe what=format lists them).").arg(type));
            node = m.make(type);
            if (type == QLatin1String("plotgroup") && !m.studies().empty()) node.props.insert(QStringLiteral("study"), m.studies().front()->tag);
        }
        const QString why = apply(node);
        if (!why.isEmpty()) return errorResult(why);
        const int at = args.contains(QLatin1String("index")) ? args.value(QLatin1String("index")).toInt() : -1;
        QString refused;
        FNode* added = m.add(parent->tag, node, at, &refused);
        if (!added) return errorResult(refused);
        if (const QString hidden = applyVisibility(*added); !hidden.isEmpty()) return errorResult(hidden);
        answer.insert(QStringLiteral("added"), nodeJson(*added, 2));
        what = tr("Add %1").arg(added->name());
    } else if (action == QLatin1String("set")) {
        FNode* n = m.find(args.value(QLatin1String("tag")).toString());
        if (!n) return errorResult(tr("There is no node %1.").arg(args.value(QLatin1String("tag")).toString()));
        const QString why = apply(*n);
        if (!why.isEmpty()) return errorResult(why);
        if (const QString hidden = applyVisibility(*n); !hidden.isEmpty()) return errorResult(hidden);
        answer.insert(QStringLiteral("set"), nodeJson(*n, 1));
        what = tr("Change %1").arg(n->name());
        // (Its visibility alone: named as the tree's Hide names it.)
        if (!visibilityArg.isUndefined() && props.isEmpty() && !args.contains(QLatin1String("label"))
            && !args.contains(QLatin1String("enabled")))
            what = (visibility == QLatin1String("hidden")        ? tr("Hide %1")
                    : visibility == QLatin1String("frame")       ? tr("Frame Only %1")
                    : visibility == QLatin1String("transparent") ? tr("Transparent %1")
                                                                 : tr("Show %1"))
                       .arg(n->name());
    } else if (action == QLatin1String("delete")) {
        const QString tag = args.value(QLatin1String("tag")).toString();
        const FNode* n = m.find(tag);
        if (!n) return errorResult(tr("There is no node %1.").arg(tag));
        what = tr("Delete %1").arg(n->name());
        QString why;
        if (!m.remove(tag, &why)) return errorResult(why);
        answer.insert(QStringLiteral("deleted"), tag);
    } else if (action == QLatin1String("move")) {
        const QString tag = args.value(QLatin1String("tag")).toString();
        int index = -1;
        FNode* parent = m.parentOf(tag, &index);
        if (!parent) return errorResult(tr("There is no node %1.").arg(tag));
        // (In 64 bits: a node at 1 moved by 2147483647 overflowed an int.)
        const int to = int(std::clamp<qint64>(qint64(index) + args.value(QLatin1String("by")).toInt(), 0, qint64(parent->children.size()) - 1));
        FNode moving = parent->children[std::size_t(index)];
        parent->children.erase(parent->children.begin() + index);
        parent->children.insert(parent->children.begin() + to, moving);
        if (parent->type == QLatin1String("geometry") && parent->children.back().type != QLatin1String("form union"))
            return errorResult(tr("Form Union stays the geometry's last feature."));
        answer.insert(QStringLiteral("moved"), QJsonObject{{QStringLiteral("tag"), tag}, {QStringLiteral("index"), to}});
        what = tr("Move %1").arg(moving.name());
    } else if (action == QLatin1String("parameters")) {
        QList<Model::Parameter> list;
        for (const QJsonValue& v : args.value(QLatin1String("parameters")).toArray()) {
            const QJsonObject o = v.toObject();
            list.append({o.value(QStringLiteral("name")).toString(), o.value(QStringLiteral("expression")).toString(),
                         o.value(QStringLiteral("description")).toString()});
        }
        m.setParameters(list);
        what = tr("Change Parameters");
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        QJsonArray values;
        for (const Model::Parameter& p : list) {
            QJsonObject po{{QStringLiteral("name"), p.name}};
            if (ps->errors.contains(p.name)) po.insert(QStringLiteral("error"), ps->errors.value(p.name));
            else po.insert(QStringLiteral("value"), formatQuantity(ps->values.value(p.name), ps->dims.value(p.name)));
            values.append(po);
        }
        answer.insert(QStringLiteral("parameters"), values);
    } else if (action == QLatin1String("twin")) {
        // A 2.5D twin beside a 3D model's full wave: its ports and PMLs, its
        // studies copied naming the twin.
        if (!three) return errorResult(tr("'twin' is a 3D model's: a 2.5D solve beside its full wave (Electromagnetic Waves, Frequency or Time Domain)."));
        const QString tag = args.value(QLatin1String("tag")).toString();
        QStringList said;
        QString why;
        const QString twin = addWave25Twin(m, tag, &said, &why);
        if (twin.isEmpty()) return errorResult(tr("%1 The model is unchanged.").arg(why));
        answer.insert(QStringLiteral("added"), nodeJson(*m.find(twin), 2));
        answer.insert(QStringLiteral("twin"), QJsonArray::fromStringList(said));
        what = tr("Add 2.5D Twin of %1").arg(m.find(tag) ? m.find(tag)->name() : tag);
    } else {
        return errorResult(tr("'action' is add, set, delete, move, parameters or twin."));
    }
    // A sweep's rows checked as they are written, not only when solved (a
    // length swept without its unit).
    checked << sweepProblems(m);
    if (three) {
        // A 3D model stays one; its geometry built again in the background
        // (fem_build waits for it, and says its domains).
        if (!m.is3D()) return errorResult(tr("A 3D model stays 3D: a 2D one is the Multiphysics tab's, a .qfem. The model is unchanged."));
        three->setModel(m, what);
        if (three->geometryStale()) {
            three->requestGeometry();
            answer.insert(QStringLiteral("geometry"), tr("being built again (fem_build waits for it and gives its domains, faces and edges)"));
        } else if (const auto& t = three->geometry().topology) {
            answer.insert(QStringLiteral("geometry"), tr("%1 domains, %2 faces, %3 edges, %4 points").arg(t->domains.size()).arg(t->faces.size()).arg(t->edges.size()).arg(t->points.size()));
        }
        checked.removeDuplicates();
        if (!checked.isEmpty()) answer.insert(QStringLiteral("check"), QJsonArray::fromStringList(checked));
        answer.insert(QStringLiteral("undo"), tr("one step of Edit > Undo; not saved (fem_model save)"));
        return jsonResult(answer);
    }
    // (Nor a 2D model's space made 3D: its choices are 2D and axisymmetric.)
    if (m.is3D())
        return errorResult(tr("A 2D model's space is 2D or axisymmetric: a 3D model is Multiphysics 3D's, in a .qfem3d of its own. "
                              "The model is unchanged."));
    doc->setModel(m, what);
    // The geometry built at once: its errors said with the change. (A
    // process flow's in the background, not waited for.)
    const QString built = doc->geometryAfterChange();
    const GeometryBuild& g = doc->builtGeometry();
    if (doc->geometryStale())
        answer.insert(QStringLiteral("geometry"), built);
    else if (g.topology)
        answer.insert(QStringLiteral("geometry"), g.ok() ? tr("%1 domains, %2 boundaries, %3 points").arg(g.topology->domains.size()).arg(g.topology->boundaries.size()).arg(g.topology->points.size())
                                                         : tr("stopped at %1: %2").arg(g.failedAt, g.errors.value(g.failedAt)));
    checked.removeDuplicates();
    if (!checked.isEmpty()) answer.insert(QStringLiteral("check"), QJsonArray::fromStringList(checked));
    answer.insert(QStringLiteral("undo"), tr("one step of Edit > Undo; not saved (fem_model save)"));
    return jsonResult(answer);
}

namespace {

QString stillBusyBefore(int timeout)
{
    return QucsControl::tr("It is still busy with other work after %1 s: nothing was built; fem_build again in a while.").arg(timeout);
}

QString stoppedBefore()
{
    return QucsControl::tr("Not built: the work it waited behind was stopped (fem_stop, Cancel), and a stop stops what waits for it too; fem_build again "
                           "to build.");
}

} // namespace

// How a call that works on a model answers \a given. Cancelled by its client, it
// has what it began (\a begun 1) stopped by \a stopIt, whose end it then answers;
// or it answers at once, and begins nothing (-1): where it waited behind what
// others asked for (0), as \a waiting says, or they asked for that work too.
QucsControl::Done QucsControl::answersFor(const Done& given, const std::shared_ptr<int>& begun, const std::function<bool()>& stopIt, const QString& waiting)
{
    const auto id = std::make_shared<int>(0);
    const Done done = [this, id, given](const QJsonObject& r) {
        stopped(*id);
        given(r);
    };
    *id = stoppable(running(), [done, stopIt, begun, waiting] {
        if (*begun == -1 || (*begun == 1 && stopIt())) return;
        const bool shared = std::exchange(*begun, -1) == 1;
        done(errorResult(shared ? tr("Cancelled by the client: the work it waited for goes on, which others asked for too.") : waiting));
    });
    return done;
}

void QucsControl::femBuild(const QJsonObject& args, const Done& given)
{
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) return fem3Build(three, args, given);
    if (!error.isEmpty()) return given(errorResult(error));
    const QString path = args.value(QLatin1String("path")).toString().trimmed();
    const bool opens = !path.isEmpty() && documentAt(path) == nullptr;
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return given(errorResult(error));
    if (!args.value(QLatin1String("until")).toString().trimmed().isEmpty()) return given(femBuilt(doc, args));
    const int timeout = waitsFor(QStringLiteral("fem_build"), args);
    const QDeadlineTimer deadline(qint64(timeout) * 1000);
    QPointer<MultiphysicsDoc> d(doc);
    // Cancelled by its client: the build it asked for stopped, as Cancel stops
    // it. What others asked for - the user's solve, say - goes on, and the call
    // ends at once.
    const auto begun = std::make_shared<int>(0);
    const auto work = std::make_shared<quint64>(0);   // the build's number
    const Done done = answersFor(given, begun, [d, work] { return d && d->stopWork(*work); },
                                 tr("Cancelled by the client: the work it waited for, which it had not begun, goes on."));
    const auto after = [this, call = running(), d, args, done, begun, work, deadline, timeout](bool ended) {
        if (*begun == -1) return;
        if (!d || d->closedWhenFree()) return done(errorResult(tr("The model was closed.")));
        if (!ended)
            return done(errorResult(tr("The geometry is still being built after %1 s, %2: it goes on (fem_build again waits more; fem_stop stops it).")
                                        .arg(timeout)
                                        .arg(d->jobProgress())));
        if (d->geometryStale()) return done(errorResult(tr("The geometry was not built (stopped).")));
        if (QString why; !d->currentGeometry(&why)) return done(errorResult(tr("The geometry stopped at %1").arg(why)));
        if (args.value(QLatin1String("what")).toString(QStringLiteral("geometry")) != QLatin1String("mesh")) return done(femBuilt(d, args));
        const auto mesh = [this, call, d, done, begun, work, deadline, timeout] {
            *begun = 1;
            runBegins(call, d);
            *work = d->buildMesh();
            runIs(call, d, *work);
            d->whenWorkEnds(*work, int(std::max<qint64>(1, deadline.remainingTime())), [this, d, done, begun, timeout](bool ended) {
                if (*begun == -1) return;
                if (!d) return done(errorResult(tr("The model was closed.")));
                if (!ended) return done(errorResult(tr("The mesh is still being built after %1 s (fem_build again waits more).").arg(timeout)));
                done(femMeshBuilt(d));
            });
        };
        if (!d->isBusy()) return mesh();
        // Behind another's work: the mesh that leaves, or one built after it.
        *begun = 0;
        const quint64 stops = d->stops();
        d->whenJobEnds(int(std::max<qint64>(1, deadline.remainingTime())), [this, d, done, begun, mesh, stops, timeout](bool ended) {
            if (*begun == -1) return;
            if (!d) return done(errorResult(tr("The model was closed.")));
            if (!ended) return done(errorResult(stillBusyBefore(timeout)));
            if (d->stops() != stops) return done(errorResult(stoppedBefore()));
            if (d->mesh() && !d->meshStale() && d->lastError().isEmpty()) return done(femMeshBuilt(d));
            mesh();
        });
    };
    // Current: at once. Else asked for - a process flow's on its thread,
    // another's at once -, or the one under way waited for.
    if (!doc->building() && !doc->geometryStale()) return after(true);
    const quint64 theirs = doc->buildAskedBy();
    // (The file opened by this very call: what it is built for as it opens is
    //  this call's. It was listed beside it, as a build of the user's.)
    const bool opening = opens && theirs != 0 && theirs == doc->opening().first;
    const bool others = !opening && (doc->isBusy() || doc->buildAwaited());
    *begun = 1;
    if (!others) runBegins(running(), doc);
    *work = opening ? theirs : doc->askGeometry();
    // (Built with what others asked for, it is no job of this call's. Whose it
    //  is: theirs, or this call's once none of them goes on asking for it - a
    //  solve stopped, say. It was the user's, also of a model that Claude
    //  opened.)
    if (!others) runIs(running(), doc, *work);
    else if (qucs_s::runs::Tracker* runs = a_app->runTracker()) runs->askedBy(doc, *work, running().caller, theirs);
    doc->whenWorkEnds(*work, timeout * 1000, after);
}

QJsonObject QucsControl::femBuilt(MultiphysicsDoc* doc, const QJsonObject& args)
{
    const QString what = args.value(QLatin1String("what")).toString(QStringLiteral("geometry"));
    QString why;
    // Up to a feature, or a process flow's step: the structure then, each
    // step's report, its regions (the model's geometry kept as it is).
    if (const QString until = args.value(QLatin1String("until")).toString().trimmed(); !until.isEmpty()) {
        const FNode* n = doc->model().find(until);
        if (n == nullptr || n->kind() == nullptr || (n->kind()->group != QLatin1String("geometry") && n->kind()->group != QLatin1String("process")))
            return errorResult(tr("'until' is a geometry feature's tag or a process flow's step's (fem_describe lists them): %1 is neither.").arg(until));
        if (what != QLatin1String("geometry")) return errorResult(tr("'until' builds the geometry: no mesh of a part of it."));
        const GeometryBuild partial = doc->showBuiltUpTo(until, &why);
        if (!partial.ok()) return errorResult(tr("Up to %1, it stopped at %2").arg(n->name(), why));
        QJsonObject o{{QStringLiteral("until"), QStringLiteral("%1 (%2)").arg(n->name(), n->tag)},
                      {QStringLiteral("geometry"), tr("%1 domains, %2 boundaries, %3 points").arg(partial.topology->domains.size())
                                                       .arg(partial.topology->boundaries.size()).arg(partial.topology->points.size())},
                      {QStringLiteral("shown"), tr("in the Graphics view (the whole geometry again: fem_build without 'until')")}};
        QJsonArray steps;
        for (const ProcessStepReport& s : partial.processSteps) {
            QJsonObject step{{QStringLiteral("step"), QStringLiteral("%1 (%2)").arg(s.name, s.tag)}, {QStringLiteral("did"), s.said},
                             {QStringLiteral("ms"), std::round(s.ms * 10) / 10}};
            if (!s.warnings.isEmpty()) step.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(s.warnings));
            steps.append(step);
        }
        if (!steps.isEmpty()) o.insert(QStringLiteral("steps"), steps);
        if (partial.process) {
            const double u = partial.topology->unitScale;
            QJsonArray regions;
            for (const ProcessRegion& r : partial.process->regions) {
                double x0 = 1e300, x1 = -1e300, y0 = 1e300, y1 = -1e300;
                for (const auto& loop : r.loops)
                    for (const QPointF& p : loop) {
                        x0 = std::min(x0, p.x());
                        x1 = std::max(x1, p.x());
                        y0 = std::min(y0, p.y());
                        y1 = std::max(y1, p.y());
                    }
                QJsonObject region{{QStringLiteral("name"), r.name}, {QStringLiteral("material"), r.material},
                                   {QStringLiteral("area"), formatQuantity(r.area() * u * u, Dim::of(2))},
                                   {QStringLiteral("spans"), tr("x %1 to %2, y %3 to %4").arg(formatQuantity(x0 * u, Dim::length()), formatQuantity(x1 * u, Dim::length()),
                                                                                              formatQuantity(y0 * u, Dim::length()), formatQuantity(y1 * u, Dim::length()))}};
                if (r.crystal) region.insert(QStringLiteral("crystal"), true);
                regions.append(region);
            }
            o.insert(QStringLiteral("regions"), regions);
        }
        return jsonResult(o);
    }
    // (Built again only when changed: a process flow's anneals ran again
    // each time, 18.7 s for a hostile flow's, its mesh made stale.)
    if (!doc->currentGeometry(&why)) return errorResult(tr("The geometry stopped at %1").arg(why));
    if (what == QLatin1String("geometry")) {
        doc->showGeometry();
        return femDescribe(QJsonObject{{QStringLiteral("path"), doc->getDocName().isEmpty() ? QString() : doc->getDocName()},
                                       {QStringLiteral("what"), QStringLiteral("geometry")},
                                       {QStringLiteral("max"), args.value(QLatin1String("max")).toInt(100)}});
    }
    return errorResult(tr("'what' is geometry or mesh."));
}

QJsonObject QucsControl::femMeshBuilt(MultiphysicsDoc* doc)
{
    if (!doc->lastError().isEmpty()) return errorResult(doc->lastError());
    const std::shared_ptr<const Mesh> mesh = doc->mesh();
    if (!mesh) return errorResult(tr("The mesh failed."));
    QJsonArray histogram;
    for (int c : mesh->histogram) histogram.append(c);
    QJsonObject o{{QStringLiteral("triangles"), int(mesh->triangles.size())},
                  {QStringLiteral("nodes"), int(mesh->nodes.size())},
                  {QStringLiteral("smallest angle"), QStringLiteral("%1°").arg(mesh->minAngle, 0, 'f', 1)},
                  {QStringLiteral("quality"), QJsonObject{{QStringLiteral("worst"), mesh->minQuality},
                                                          {QStringLiteral("mean"), mesh->meanQuality},
                                                          {QStringLiteral("tenths"), histogram}}}};
    // (Its sizes' warnings: an hmax not used, said - a mesh was the preset's without a word.)
    if (!doc->lastWarnings().isEmpty()) o.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(doc->lastWarnings()));
    if (doc->meshStale())
        o.insert(QStringLiteral("changed since"), tr("The model was changed while it was meshed: this is of it as it was (fem_build again meshes it as it is)."));
    return jsonResult(o);
}

void QucsControl::femStop(const QJsonObject& args, const Done& done)
{
    // As the model tab's Cancel: the job asked to stop, waited for - it
    // stops at its next check (a time step, a frequency, a sweep's point, a
    // coupled loop's iteration, a semiconductor's Newton step).
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) return fem3Stop(three, args, done);
    if (!error.isEmpty()) return done(errorResult(error));
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return done(errorResult(error));
    if (!doc->isBusy() && !doc->building())
        return done(jsonResult(QJsonObject{{QStringLiteral("stopped"), false},
                                           {QStringLiteral("note"), tr("Nothing is being built or solved in %1.").arg(titleOf(doc))}}));
    const qsizetype before = doc->messages().size();
    doc->cancelJob();
    const int timeout = waitsFor(QStringLiteral("fem_stop"), args);
    QPointer<MultiphysicsDoc> d(doc);
    // (What it stopped alone: a solve another call started as that one ended
    // was waited for too, and it said "stopped" once that was solved.)
    doc->whenJobEnds(timeout * 1000, [this, d, done, before, timeout](bool ended) {
        if (!d) return done(jsonResult(QJsonObject{{QStringLiteral("stopped"), true}, {QStringLiteral("note"), tr("The model was closed.")}}));
        if (!ended)
            return done(errorResult(tr("Asked to stop, still at work after %1 s: it stops at its next check (fem_stop again waits more).").arg(timeout)));
        QJsonObject o{{QStringLiteral("stopped"), true}};
        // What it said as it stopped (the solutions it had kept stay).
        QJsonArray said;
        const QStringList messages = d->messages();
        for (qsizetype i = std::max<qsizetype>(0, std::min(before, messages.size()) - 1); i < messages.size(); ++i) said.append(messages.at(i));
        if (!said.isEmpty()) o.insert(QStringLiteral("log"), said);
        done(jsonResult(o));
    }, true);
}

/// A mode (state) asked of \a set, of modes: from 1 to the most it has -
/// else why not (it was clamped: mode 5 of 4 gave the 4th, 0 the 1st, and a
/// plot group kept "mode": 9).
static QString modeAsked(const SolutionSet& set, int mode)
{
    int most = 0;
    bool modal = false;
    for (const auto& s : set.solutions) {
        modal = modal || s->modeAnalysis;
        for (int k = 0; k < s->snapshotCount(); ++k) most = std::max(most, s->snapshotMode(k));
    }
    const QString what = !set.solutions.empty() && set.solutions.front()->quantumStates ? QObject::tr("state") : QObject::tr("mode");
    // (No modes here: not this study's - fem_evaluate looks in the others.)
    if (!modal) return QString();
    if (mode < 1 || mode > most) return QObject::tr("%1 %2: it has %3 (from 1 to %3)").arg(what).arg(mode).arg(most);
    return QString();
}

void QucsControl::femSolve(const QJsonObject& args, const Done& given)
{
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) return fem3Solve(three, args, given);
    if (!error.isEmpty()) return given(errorResult(error));
    for (const char* key : {"solver", "force"})
        if (args.contains(QLatin1String(key)))
            return given(errorResult(tr("'%1' is a 3D model's: a 2D model's direct solver is Multiphysics > Settings', and it has no memory "
                                        "limit.").arg(QLatin1String(key))));
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return given(errorResult(error));
    const QString study = args.value(QLatin1String("study")).toString();
    const int timeout = waitsFor(QStringLiteral("fem_solve"), args);
    QPointer<MultiphysicsDoc> d(doc);
    // Cancelled by its client (the user stopped Claude): its solve stopped,
    // as fem_stop stops it - or not begun, where it waits behind another's.
    auto begun = std::make_shared<int>(0);   // 1: its solve begun, -1: cancelled
    const auto work = std::make_shared<quint64>(0);   // ... by its number
    const Done done = answersFor(given, begun, [d, work] { return d && d->stopWork(*work); }, tr("Cancelled by the client before it began."));
    // (Waited for without a loop of its own: whenJobEnds.)
    const auto solve = [this, call = running(), d, study, timeout, args, done, begun, work] {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        *begun = 1;
        runBegins(call, d);
        *work = d->compute(study);
        runIs(call, d, *work);
        d->whenWorkEnds(*work, timeout * 1000, [this, d, study, timeout, args, done, begun](bool ended) {
            if (*begun == -1) return;
            if (!d) return done(errorResult(tr("The model was closed.")));
            if (!ended)
                return done(errorResult(tr("Still solving after %1 s, %2: it goes on (fem_describe says how far, and when it is solved; "
                                           "fem_stop stops it, a sweep's points before kept).")
                                            .arg(timeout)
                                            .arg(d->jobProgress())));
            done(femSolved(d, args, study));
        });
    };
    if (!doc->isBusy() && !doc->workAwaited()) return solve();
    // (Stopped meanwhile - fem_stop, Cancel -: not started. It started as the
    // stopped job ended, undoing the stop.)
    const quint64 stops = doc->stops();
    doc->whenJobEnds(1000, [this, d, done, begun, solve, stops](bool ended) {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        if (!ended) return done(errorResult(tr("It is busy building or solving; fem_solve again in a while.")));
        if (d->stops() != stops)
            return done(errorResult(tr("Not solved: the work it waited behind was stopped (fem_stop, Cancel), and a stop stops what "
                                       "waits for it too; fem_solve again to solve.")));
        solve();
    });
}

QJsonObject QucsControl::femSolved(MultiphysicsDoc* doc, const QJsonObject& args, const QString& study)
{
    if (!doc->lastError().isEmpty()) return errorResult(doc->lastError());
    const std::shared_ptr<SolutionSet> set = doc->solutions(study);
    if (!set || set->solutions.empty()) return errorResult(tr("It was not solved."));
    // A solution's globals as said: at its last output time - a mode
    // analysis's the mode chosen there, as fem_evaluate's (its last mode
    // was said at a sweep's last point, the chosen one at the others).
    auto atItsLast = [](Solution& s) {
        int k = s.snapshotCount() - 1;
        // (A resonator's: the mode kept for the steps after.)
        if (s.eigenfrequencies)
            for (int j = 0; j < s.snapshotCount(); ++j)
                if (s.snapshotChosen(j)) k = j;
        if (s.modeAnalysis && !s.eigenfrequencies && k >= 0) {
            int first = k;
            for (int j = k; j >= 0 && s.snapshotFrequency(j) == s.snapshotFrequency(k); --j) first = j;
            k = first;
            for (int j = first; j < s.snapshotCount(); ++j)
                if (s.snapshotChosen(j)) {
                    k = j;
                    break;
                }
        }
        s.select(k);
    };
    const std::shared_ptr<Solution> sol = set->solutions.back();
    atItsLast(*sol);
    QJsonObject globals;
    for (const Variable& v : sol->globals()) globals.insert(v.name, sol->globalText(v.name));
    // A sweep's solutions, each with its globals (at its last time).
    QJsonArray swept;
    if (set->solutions.size() > 1)
        for (std::size_t i = 0; i < set->solutions.size() && i < 50; ++i) {
            Solution& s = *set->solutions[i];
            atItsLast(s);
            QJsonObject g;
            for (const Variable& v : s.globals()) g.insert(v.name, s.globalText(v.name));
            swept.append(QJsonObject{{QStringLiteral("point"), int(i) + 1}, {QStringLiteral("parameters"), s.label}, {QStringLiteral("globals"), g}});
        }
    QJsonArray derived;
    for (const FNode& d : doc->model().results().child(QStringLiteral("derived"))->children) {
        if (!d.enabled) continue;
        const DerivedResult r = doc->evaluate(d.tag);
        QJsonObject values;
        // (Of many times or parameter values: the last 40. Of one run - a
        // Harmonics' 30, each named by itself alone -: all, H1 first; the
        // last 40 left H1 and H2 out.)
        bool labelled = false;
        for (const DerivedValue& v : r.values) labelled = labelled || v.name.contains(QLatin1String(": "));
        const int from = std::max(0, int(r.values.size()) - (labelled ? 40 : 200));
        for (int i = from; i < int(r.values.size()); ++i) values.insert(r.values[i].name, r.values[i].text);
        QJsonObject o{{QStringLiteral("tag"), d.tag}, {QStringLiteral("name"), d.name()}, {QStringLiteral("values"), values}};
        if (from > 0) o.insert(QStringLiteral("note"), tr("%1 values: the last 40 here; fem_evaluate %2 with 'all' gives each (%2.<name> one)").arg(r.values.size()).arg(d.tag));
        else if (!r.note.isEmpty()) o.insert(QStringLiteral("note"), r.note);
        if (!r.error.isEmpty()) o.insert(QStringLiteral("error"), r.error);
        derived.append(o);
    }
    int dofs = 0;
    for (const Field& f : sol->fields())
        if (f.solved) dofs += f.unknowns >= 0 ? f.unknowns : f.space->size() * f.count();
    QJsonObject extra;
    if (!swept.isEmpty()) {
        extra.insert(QStringLiteral("sweep"), QJsonObject{{QStringLiteral("parameters"), QJsonArray::fromStringList(set->swept)},
                                                          {QStringLiteral("solutions"), int(set->solutions.size())},
                                                          {QStringLiteral("each"), swept}});
    }
    if (sol->modeAnalysis) {
        // Each mode's effective index and loss; each quantum state's energies.
        QJsonArray modes;
        const bool states = sol->quantumStates;
        const int was = sol->selected();
        // (A resonator's modes to seven figures: a VCSEL's split by 0.01 nm.)
        bool resonator = false;
        for (const Variable& v : sol->globals()) resonator = resonator || v.name.endsWith(QLatin1String(".Q"));
        const int digits = resonator ? 7 : 4;
        for (int k = 0; k < sol->snapshotCount() && k < 60; ++k) {
            sol->select(k);
            QJsonObject m{{states ? QStringLiteral("state") : QStringLiteral("mode"), sol->snapshotMode(k)}};
            if (!states) m.insert(QStringLiteral("frequency"), formatQuantity(sol->snapshotFrequency(k), Dim::of(0, 0, -1), digits));
            for (const Variable& v : sol->globals()) {
                const bool wanted = states ? v.name.endsWith(QLatin1String(".E_e")) || v.name.endsWith(QLatin1String(".E_hh"))
                                                 || v.name.endsWith(QLatin1String(".E_lh"))
                                           : v.name.endsWith(QLatin1String(".neff")) || v.name.endsWith(QLatin1String(".loss"))
                                                 || v.name.endsWith(QLatin1String(".lambda")) || v.name.endsWith(QLatin1String(".Q"))
                                                 || (v.name.endsWith(QLatin1String(".lambda0")) && sol->global(v.name.chopped(7) + QStringLiteral("Q")));
                const std::optional<double> g = sol->global(v.name);
                if (wanted && g && std::isfinite(*g))
                    m.insert(v.name, states ? formatQuantity(*g / 1.602176634e-19, Dim()) + QStringLiteral(" eV") : sol->globalText(v.name, digits));
            }
            modes.append(m);
        }
        sol->select(was);
        extra.insert(states ? QStringLiteral("states") : QStringLiteral("modes"), modes);
        // (Seven figures are the solve's, not the mesh's: a VCSEL's modes
        // moved 0.06 nm on finer meshes, its LP11 group's 7 pm splitting
        // 27-33 pm, reordered - the oxide's corner.)
        if (resonator)
            extra.insert(QStringLiteral("figures"), tr("seven: the solve's on this mesh - its error is the mesh's, larger: before reading "
                                                       "the splittings of close modes, solve again with a finer mesh"));
    }
    if (sol->snapshotCount() > 0)
        extra.insert(sol->photonAxis == 3 ? QStringLiteral("bands") : sol->photonAxis > 0 ? QStringLiteral("spectrum") : sol->frequencyDomain ? QStringLiteral("frequencies") : QStringLiteral("times"),
                     QJsonObject{{QStringLiteral("outputs"), sol->snapshotCount()},
                                 {QStringLiteral("from"), sol->photonAxis > 0 ? sol->snapshotText(0) : formatQuantity(sol->snapshotValue(0), sol->snapshotDim())},
                                 {QStringLiteral("to"), sol->photonAxis > 0 ? sol->snapshotText(sol->snapshotCount() - 1)
                                                                            : formatQuantity(sol->snapshotValue(sol->snapshotCount() - 1), sol->snapshotDim())},
                                 {QStringLiteral("globals at"), sol->eigenfrequencies && sol->selected() >= 0
                                                                    ? tr("mode %1, the one kept for the steps after").arg(sol->snapshotMode(sol->selected()))
                                                                    : tr("the last")}});
    // (A sweep's seconds: all its points', not its last one's - to the
    // millisecond: 0.4460000000000003 was a sum's noise, the update check of
    // 8bd5709; its log the last point's, the sweep's said after it.)
    // (Points solved at once: the sweep's own time, theirs overlapping.)
    double seconds = 0;
    for (const auto& one : set->solutions) seconds += one->seconds;
    if (sol->atOnce > 1) seconds = sol->sweepSeconds;
    seconds = std::round(seconds * 1000) / 1000;
    QStringList log = sol->log;
    if (set->solutions.size() > 1 && sol->atOnce > 1)
        log << tr("The sweep: %1 points, %2 at once, in %3 s (the lines above the last point's)").arg(set->solutions.size()).arg(sol->atOnce).arg(seconds);
    else if (set->solutions.size() > 1)
        log << tr("The sweep: %1 points in %2 s (the lines above the last point's)").arg(set->solutions.size()).arg(seconds);
    QJsonObject result{{QStringLiteral("study"), sol->studyTag},
                                  {QStringLiteral("seconds"), seconds},
                                  {QStringLiteral("unknowns"), dofs},
                                  {QStringLiteral("triangles"), int(sol->mesh().triangles.size())},
                                  {QStringLiteral("log"), QJsonArray::fromStringList(log)},
                                  {QStringLiteral("globals"), globals},
                                  {QStringLiteral("derived values"), derived},
                                  {QStringLiteral("shown"), doc->shownPlotGroup().isEmpty() ? QString() : doc->model().find(doc->shownPlotGroup())->name()}};
    for (auto it = extra.begin(); it != extra.end(); ++it) result.insert(it.key(), it.value());
    if (doc->solutionStale(study))
        result.insert(QStringLiteral("changed since"), tr("The model was changed while it was solved: this is of it as it was (fem_solve again solves it as it is)."));
    // (A sweep stopped before its last point: its points before kept.)
    if (!set->stopped.isEmpty()) result.insert(QStringLiteral("stopped"), set->stopped);
    // (A Newton's method that did not converge, a coupling that did not
    // agree: said here, not only in the log.)
    if (!doc->lastWarnings().isEmpty()) result.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(doc->lastWarnings()));
    return jsonResult(result);
}

namespace {

// A value and the SI number of it, as an answer carries the two. JSON has
// no number for inf or nan - QJsonValue writes null, so a caller reading
// 'SI' saw nothing of the value's kind - so neither is given as a number:
// the words say what it is.
void insertValue(QJsonObject* into, const QString& text, double value)
{
    into->insert(QStringLiteral("value"), text);
    if (std::isfinite(value)) {
        into->insert(QStringLiteral("SI"), value);
        return;
    }
    into->insert(QStringLiteral("SI note"),
                 QucsControl::tr("%1: JSON has no number for it, so there is no 'SI'.")
                     .arg(std::isnan(value) ? QucsControl::tr("not a number")
                                            : value > 0 ? QucsControl::tr("infinite") : QucsControl::tr("infinite, negative")));
}

// The reference numbers a call is measured against (every benchmark needed a script of its own): a number (the one value's),
// an object of name to number, or a table file - its rows a name and a
// number, apart by a comma, a semicolon, a tab or spaces, with comment
// lines (# ! % //) and a header left out. False and why in \a error.
bool referenceNumbers(const QJsonValue& given, const QString& beside, QJsonObject* into, QString* error)
{
    if (given.isDouble()) {
        into->insert(QString(), given.toDouble());
        return true;
    }
    if (given.isObject()) {
        const QJsonObject o = given.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (!it.value().isDouble()) {
                *error = QucsControl::tr("'reference': %1 is not a number (each name's value is one).").arg(it.key());
                return false;
            }
            into->insert(it.key(), it.value().toDouble());
        }
        if (into->isEmpty()) *error = QucsControl::tr("'reference' is empty: a number, {name: number}, or a table's file.");
        return !into->isEmpty();
    }
    const QString name = given.toString().trimmed();
    if (name.isEmpty()) {
        *error = QucsControl::tr("'reference' is a number (the one value's), {name: number}, or the file of a table of names and "
                                 "numbers.");
        return false;
    }
    // A number sent as text - 'reference': "1e-10" - is the one value's
    // number, not the name of a file. ('reference' takes a number, an
    // object or a file, so asNumbers leaves text alone.)
    bool number = false;
    const double one = name.toDouble(&number);
    if (number && std::isfinite(one)) {
        into->insert(QString(), one);
        return true;
    }
    if (number) {
        *error = QucsControl::tr("'reference': %1 is no number to measure against.").arg(name);
        return false;
    }
    const QString file = QFileInfo(name).isAbsolute() ? name : QDir(beside).absoluteFilePath(name);
    QFile f(QFileInfo(file).isFile() ? file : absolute(name));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *error = QucsControl::tr("'reference': %1 could not be read (%2).").arg(QDir::toNativeSeparators(file), f.errorString());
        return false;
    }
    const QStringList lines = QString::fromUtf8(f.read(4 << 20)).split(QLatin1Char('\n'));
    static const QRegularExpression between(QStringLiteral("[,;\\t]|\\s{1,}"));
    for (const QString& line : lines) {
        const QString row = line.trimmed();
        if (row.isEmpty() || row.startsWith(QLatin1Char('#')) || row.startsWith(QLatin1Char('!')) || row.startsWith(QLatin1Char('%'))
            || row.startsWith(QLatin1String("//")))
            continue;
        const QStringList cells = row.split(between, Qt::SkipEmptyParts);
        if (cells.size() < 2) continue;
        bool number = false;
        const double value = cells.at(1).toDouble(&number);
        // (A header - "name,value" - and a row of words: left out.)
        if (!number) continue;
        into->insert(cells.at(0), value);
    }
    if (into->isEmpty()) {
        *error = QucsControl::tr("'reference': %1 holds no row of a name and a number.").arg(QDir::toNativeSeparators(file));
        return false;
    }
    return true;
}

// The names \a values answer to, as a reference row must name them.
QString namesOfValues(const QJsonArray& values, const QString& expression)
{
    QStringList names;
    for (const QJsonValue& v : values) {
        const QJsonObject one = v.toObject();
        names << (one.contains(QLatin1String("name")) ? one.value(QLatin1String("name")).toString() : expression);
    }
    names.removeDuplicates();
    return names.join(QStringLiteral(", "));
}

// \a values measured against \a reference: each one's reference, the
// difference and the difference in per cent; the largest in \a worst with
// its name in \a worstName, and how many were matched.
QJsonArray valuesAgainst(const QJsonArray& values, const QJsonObject& reference, const QString& expression, double* worst,
                         QString* worstName, int* matched, QStringList* unmatched)
{
    QJsonArray out;
    QSet<QString> met;
    for (const QJsonValue& v : values) {
        QJsonObject one = v.toObject();
        const QString name = one.contains(QLatin1String("name")) ? one.value(QLatin1String("name")).toString() : expression;
        // One number for one value, whatever it is named - but only where
        // it was given without a name at all ('reference': 1e-10 arrives
        // under an empty key). A number given under a name is matched by
        // that name: one that names nothing used to be measured against
        // anyway, and counted as matched so the answer said nothing of it.
        QJsonValue want = reference.value(name);
        if (want.isUndefined() && reference.size() == 1 && values.size() == 1 && reference.constBegin().key().isEmpty())
            want = reference.constBegin().value();
        if (!want.isDouble() || !one.contains(QLatin1String("SI"))) {
            out.append(one);
            continue;
        }
        const double is = one.value(QLatin1String("SI")).toDouble(), should = want.toDouble();
        const double by = is - should;
        one.insert(QStringLiteral("reference"), should);
        one.insert(QStringLiteral("difference"), by);
        if (should != 0) {
            const double relative = std::abs(by / should);
            one.insert(QStringLiteral("difference %"), std::round(by / should * 1e6) / 1e4);
            if (relative > *worst) {
                *worst = relative;
                *worstName = name;
            }
        }
        ++*matched;
        // (Named, or the one unnamed number - whose key is empty, and which
        // 'unmatched' leaves out.)
        met.insert(reference.contains(name) ? name : QString());
        out.append(one);
    }
    // The rows of the reference that no value answers to: named, not only
    // counted.
    if (unmatched != nullptr)
        for (auto it = reference.constBegin(); it != reference.constEnd(); ++it)
            if (!met.contains(it.key())) *unmatched << it.key();
    return out;
}

} // namespace

void QucsControl::femOptimize(const QJsonObject& args, const Done& given)
{
    QString error;
    if (fem3DocumentFor(args, &error) != nullptr || !error.isEmpty())
        return given(errorResult(error.isEmpty() ? tr("fem_optimize optimizes 2D models alone yet.") : error));
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return given(errorResult(error));
    const QString action = args.value(QLatin1String("action")).toString(QStringLiteral("run")).trimmed();
    if (action != QLatin1String("run") && action != QLatin1String("result") && action != QLatin1String("apply"))
        return given(errorResult(tr("'action' is run, result or apply, not \"%1\".").arg(action)));
    if (args.contains(QLatin1String("point")) && args.value(QLatin1String("point")).toInt(0) < 1)
        return given(errorResult(tr("'point' is a design of a Pareto front, from 1.")));
    if (args.contains(QLatin1String("history")) && args.value(QLatin1String("history")).toInt(-2) < -1)
        return given(errorResult(tr("'history' is how many of its last rows: 0 none, -1 all it kept.")));
    if (args.contains(QLatin1String("timeout")) && args.value(QLatin1String("timeout")).toDouble(-1) < 1)
        return given(errorResult(tr("'timeout' is how many seconds it is waited for, 1 or more (600 when not given).")));
    const QString tag = args.value(QLatin1String("optimization")).toString().trimmed();
    const FNode* node = optimizationNode(doc->model(), tag);
    if (node == nullptr) {
        QStringList tags;
        for (const FNode* n : optimizationNodes(doc->model())) tags << n->tag;
        return given(errorResult(tags.isEmpty() ? tr("The model has no optimization: fem_edit adds one (type optimization, parent optimizations; fem_describe what=format lists what it takes).")
                                                : tr("There is no optimization %1: the model has %2.").arg(tag, tags.join(QStringLiteral(", ")))));
    }
    const QString found = node->tag;
    if (action == QLatin1String("result")) return given(femOptimized(doc, args, found));
    const int point = args.value(QLatin1String("point")).toInt(0);
    const auto apply = [this, doc, found, point, args]() {
        QStringList written;
        QString why;
        // (Said before writing: once written in, the result is no longer of a changed model.)
        const bool old = doc->optimizationStale(found);
        if (!doc->applyOptimum(found, point, &written, &why)) return errorResult(why);
        QJsonObject answer{{QStringLiteral("written in"), QJsonArray::fromStringList(written)},
                           {QStringLiteral("note"), why.isEmpty() ? tr("One step of Undo. fem_solve solves the model there.") : why}};
        if (old)
            answer.insert(QStringLiteral("changed since"),
                          tr("The model has changed since this result: these values were the optimum of the model as it was, "
                             "and may not be of this one. Undo takes them back; run it again for this model's."));
        return jsonResult(answer);
    };
    if (action == QLatin1String("apply")) {
        if (doc->isBusy()) return given(errorResult(tr("It is busy building or solving; fem_optimize action=apply in a while.")));
        return given(apply());
    }
    const int timeout = waitsFor(QStringLiteral("fem_optimize"), args);
    QPointer<MultiphysicsDoc> d(doc);
    auto begun = std::make_shared<int>(0);   // 1: its run begun, -1: cancelled
    const auto work = std::make_shared<quint64>(0);   // ... by its number
    const Done done = answersFor(given, begun, [d, work] { return d && d->stopWork(*work); }, tr("Cancelled by the client before it began."));
    const bool applyAfter = args.value(QLatin1String("apply_optimum")).toBool();
    const quint64 caller = a_callers.isEmpty() ? 0 : a_callers.last();
    const auto run = [this, call = running(), d, found, timeout, args, done, begun, work, applyAfter, point, caller] {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        *begun = 1;
        runBegins(call, d);
        *work = d->optimize(found);
        runIs(call, d, *work);
        // (Not begun: what cannot be run, said at once.)
        d->whenWorkEnds(*work, timeout * 1000, [this, d, found, timeout, args, done, begun, applyAfter, point, caller](bool ended) {
            if (*begun == -1) return;
            if (!d) return done(errorResult(tr("The model was closed.")));
            if (!ended)
                return done(errorResult(tr("Still optimizing after %1 s, %2: it goes on (fem_describe says how far; fem_stop stops it with the best point so far; fem_optimize action=result reads it once it has ended).")
                                            .arg(timeout)
                                            .arg(d->jobProgress())));
            if (!d->lastError().isEmpty()) return done(errorResult(d->lastError()));
            QJsonObject answer = femOptimized(d, args, found);
            if (applyAfter) {
                QStringList written;
                QString why;
                // (Written in for its caller, who asked: its edit.)
                const quint64 editor = QucsDoc::editor();
                QucsDoc::setEditor(caller);
                const bool ok = d->applyOptimum(found, point, &written, &why);
                QucsDoc::setEditor(editor);
                QJsonDocument parsed = QJsonDocument::fromJson(answer.value(QStringLiteral("content")).toArray().first().toObject().value(QStringLiteral("text")).toString().toUtf8());
                QJsonObject o = parsed.object();
                if (ok) {
                    o.insert(QStringLiteral("written in"), QJsonArray::fromStringList(written));
                    if (!why.isEmpty()) o.insert(QStringLiteral("note"), why);
                } else {
                    o.insert(QStringLiteral("not written in"), why);
                }
                answer = jsonResult(o);
            }
            done(answer);
        });
    };
    if (!doc->isBusy() && !doc->workAwaited()) return run();
    const quint64 stops = doc->stops();
    doc->whenJobEnds(1000, [this, d, done, begun, run, stops](bool ended) {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        if (!ended) return done(errorResult(tr("It is busy building or solving; fem_optimize again in a while.")));
        if (d->stops() != stops) return done(errorResult(tr("Not run: the work it waited behind was stopped (fem_stop, Cancel), and a stop stops what waits for it too; fem_optimize again to run it.")));
        run();
    });
}

QJsonObject QucsControl::femOptimized(MultiphysicsDoc* doc, const QJsonObject& args, const QString& tag)
{
    const std::optional<OptimizationResult> kept = doc->optimizationResult(tag);
    if (!kept) return errorResult(tr("%1 has not been run: fem_optimize runs it.").arg(tag));
    const OptimizationResult& r = *kept;
    if (!r.error.isEmpty()) return errorResult(r.error);
    QJsonObject o{{QStringLiteral("optimization"), tag},
                  {QStringLiteral("method"), r.method},
                  {QStringLiteral("status"), r.status},
                  {QStringLiteral("summary"), r.summary},
                  {QStringLiteral("evaluations"), r.evaluations},
                  {QStringLiteral("solves"), r.solves},
                  {QStringLiteral("failed"), r.failed},
                  {QStringLiteral("seconds"), r.seconds}};
    if (doc->optimizationStale(tag)) o.insert(QStringLiteral("changed since"), tr("The model changed since this run: run it again to see it as it is."));
    if (!r.feasible) o.insert(QStringLiteral("feasible"), false);
    auto values = [](const QList<OptimizationResult::Value>& list) {
        QJsonArray a;
        for (const OptimizationResult::Value& v : list) {
            QJsonObject one{{QStringLiteral("name"), v.name}};
            insertValue(&one, v.text, v.value);
            a.append(one);
        }
        return a;
    };
    if (!r.parameters.isEmpty()) o.insert(QStringLiteral("best"), values(r.parameters));
    if (!r.measured.isEmpty()) o.insert(QStringLiteral("objectives there"), values(r.measured));
    if (std::isfinite(r.yield)) o.insert(QStringLiteral("yield"), r.yield);
    if (std::isfinite(r.cpk)) o.insert(QStringLiteral("worst Cpk"), r.cpk);
    if (!r.constraints.isEmpty()) o.insert(QStringLiteral("limits"), QJsonArray::fromStringList(r.constraints));
    if (!r.notes.isEmpty()) o.insert(QStringLiteral("notes"), QJsonArray::fromStringList(r.notes));
    if (!r.search.isEmpty()) o.insert(QStringLiteral("search"), QJsonArray::fromStringList(r.search));
    if (!r.front.empty()) {
        QJsonArray designs;
        const int parameters = int(r.columns.size()) - int(r.kinds.size());
        int number = 0;
        for (const OptimizationResult::FrontPoint& p : r.front) {
            QJsonObject values_, measured;
            for (int i = 0; i < parameters && std::size_t(i) < p.values.size(); ++i) values_.insert(r.columns.at(i), p.values[std::size_t(i)]);
            for (int i = 0; i < int(r.kinds.size()) && std::size_t(i) < p.measured.size(); ++i)
                if (std::isfinite(p.measured[std::size_t(i)])) measured.insert(r.columns.value(parameters + i), p.measured[std::size_t(i)]);
            designs.append(QJsonObject{{QStringLiteral("point"), ++number}, {QStringLiteral("values"), values_}, {QStringLiteral("objectives"), measured}});
        }
        o.insert(QStringLiteral("Pareto front"), designs);
    }
    const int rows = args.value(QLatin1String("history")).toInt(20);
    if (rows != 0 && !r.history.empty()) {
        QJsonArray lines;
        const std::size_t from = rows < 0 || std::size_t(rows) >= r.history.size() ? 0 : r.history.size() - std::size_t(rows);
        for (std::size_t i = from; i < r.history.size(); ++i) {
            const OptimizationRow& row = r.history[i];
            QJsonArray cells{row.index};
            for (double v : row.values) cells.append(std::isfinite(v) ? QJsonValue(v) : QJsonValue());
            for (double v : row.measured) cells.append(std::isfinite(v) ? QJsonValue(v) : QJsonValue());
            cells.append(std::isfinite(row.cost) ? QJsonValue(row.cost) : QJsonValue());
            cells.append(row.best);
            if (!row.why.isEmpty()) cells.append(row.why.section(QLatin1Char('\n'), 0, 0).left(200));
            lines.append(cells);
        }
        QStringList columns{tr("solve")};
        columns << r.columns << tr("cost") << tr("best so far");
        o.insert(QStringLiteral("history"), QJsonObject{{QStringLiteral("columns"), QJsonArray::fromStringList(columns)},
                                                        {QStringLiteral("rows"), lines},
                                                        {QStringLiteral("kept"), int(r.history.size())}});
    }
    if (r.canApply() && r.front.empty()) o.insert(QStringLiteral("applied"), tr("no: fem_optimize action=apply writes it into the parameters (one step of Undo)."));
    return jsonResult(o);
}

QJsonObject QucsControl::femEvaluate(const QJsonObject& args)
{
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) return fem3Evaluate(three, args);
    if (!error.isEmpty()) return errorResult(error);
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return errorResult(error);
    const QString study = args.value(QLatin1String("study")).toString();
    // A Derived Values node's values: each (its tag, lp1) or one (lp1.Z0_odd)
    // - as a Global graph takes them -, of its study when none is given.
    const auto derivedOf = [doc](const QString& text) -> const FNode* {
        static const QRegularExpression form(QStringLiteral("^([A-Za-z_]\\w*)(\\.\\w+)?$"));
        const QRegularExpressionMatch m = form.match(text.trimmed());
        if (!m.hasMatch()) return nullptr;
        const FNode* n = doc->model().find(m.captured(1));
        return n != nullptr && n->kind() != nullptr && n->kind()->group == QLatin1String("derived") ? n : nullptr;
    };
    std::shared_ptr<SolutionSet> set = doc->solutions(study);
    QString usedStudy;
    // A process flow's step: its state - its dopants, the values derived
    // down its column at 'x'.
    const QString stepArg = args.value(QLatin1String("step")).toString().trimmed();
    if (!stepArg.isEmpty()) {
        QString why;
        const QString tag = processStepTag(doc->model(), stepArg, &why);
        if (tag.isEmpty()) return errorResult(why);
        std::optional<double> x;
        if (args.contains(QLatin1String("x"))) x = args.value(QLatin1String("x")).toDouble();
        set = doc->processSolutions(tag, x, &why);
        if (!set) return errorResult(why);
        usedStudy = tag;
    }
    if (study.trimmed().isEmpty() && stepArg.isEmpty())
        for (const QString& part : args.value(QLatin1String("expression")).toString().split(QLatin1Char(';')))
            if (const FNode* n = derivedOf(namedExpression(part).expression); n != nullptr && !n->text(QStringLiteral("study")).isEmpty()) {
                if (const std::shared_ptr<SolutionSet> its = doc->solutions(n->text(QStringLiteral("study"))); its && !its->solutions.empty()) {
                    set = its;
                    usedStudy = doc->studyTag(n->text(QStringLiteral("study")));
                }
                break;
            }
    if ((!set || set->solutions.empty()) && study.trimmed().isEmpty() && stepArg.isEmpty())
        // (No study given and the first not solved: the first that is.)
        for (const Node* st : doc->model().studies())
            if (const std::shared_ptr<SolutionSet> other = doc->solutions(st->tag); other && !other->solutions.empty()) {
                set = other;
                usedStudy = st->tag;
                break;
            }
    if (!set || set->solutions.empty()) return errorResult(tr("The study is not solved yet: fem_solve solves it."));
    // A point past the last: refused - the last was taken, and answered as
    // if asked (the check of a4ff84a, 6.1). A sweep's points; with none, a
    // Laser L-I's or a Valence Bands step's.
    if (const int point = args.value(QLatin1String("point")).toInt(0); point > 0 && !args.value(QLatin1String("all")).toBool()) {
        const Solution& first = *set->solutions.front();
        const int n = int(set->solutions.size());
        const bool bands = first.frequencyDomain && first.photonAxis == 3;
        const int count = n > 1 ? n : first.biasAxis || bands ? first.snapshotCount() : 1;
        if (point > count)
            return errorResult(n > 1          ? tr("There is no point %1: its sweep has %2 points (from 1).").arg(point).arg(count)
                               : bands         ? tr("There is no point %1: its valence bands have %2 values of k (from 1).").arg(point).arg(count)
                               : first.biasAxis ? tr("There is no point %1: its L-I has %2 points (from 1).").arg(point).arg(count)
                                                : tr("There is no point %1: the study has one solution, no sweep - 'point' picks a sweep's "
                                                     "('time' or 'frequency' one of its own).")
                                                      .arg(point));
    }
    const QString expression = args.value(QLatin1String("expression")).toString();
    if (expression.trimmed().isEmpty()) return errorResult(tr("What? ('expression': V, es.normE, T, es.C11...)"));
    // Several, split by ';': each at each point, or each a global value.
    QStringList items;
    for (const QString& part : expression.split(QLatin1Char(';')))
        if (!part.trimmed().isEmpty()) items << part.trimmed();
    const QString unit = args.value(QLatin1String("unit")).toString();
    const QString over = args.value(QLatin1String("over")).toString();
    if (!over.isEmpty()
        && !QStringList{QStringLiteral("integral"), QStringLiteral("average"), QStringLiteral("maximum"), QStringLiteral("minimum")}.contains(
            args.value(QLatin1String("kind")).toString(QStringLiteral("integral"))))
        return errorResult(tr("'kind' is integral, average, maximum or minimum."));
    // Which solutions: a time, a sweep's point, or all of them; a mode (a
    // state), all of them taking it alone.
    const bool all = args.value(QLatin1String("all")).toBool();
    const int mode = args.contains(QLatin1String("state")) ? args.value(QLatin1String("state")).toInt(0) : args.value(QLatin1String("mode")).toInt(0);
    QString time = args.value(QLatin1String("time")).toVariant().toString();
    const QString frequency = args.value(QLatin1String("frequency")).toVariant().toString();
    struct Found {
        QJsonArray values;
        QStringList errors;
        QString note, solutions;
        bool any = false;
    };
    struct Global {
        int point;
        QString name;
        int index;   // in the values
    };
    auto evaluateIn = [&all, &args, &frequency, &items, &mode, &over, &time, &unit, &derivedOf](const SolutionSet& in) {
        Found out;
        std::vector<Global> global;
        QString asked;
        const std::vector<Instance> which = instances(in, all, args.value(QLatin1String("point")).toInt(0), time, frequency, mode, &asked);
        if (which.empty()) {
            out.errors << (asked.isEmpty() ? tr("No such solution.") : asked);
            return out;
        }
        out.any = true;
        if (which.size() > 1 || !which.front().label.isEmpty())
            out.solutions = which.size() > 1 ? tr("%1: each value's name says which").arg(which.size()) : which.front().label;
        // (One point locator a mesh: a study in time has every snapshot on one.)
        std::unordered_map<const qucs_s::fem::Mesh*, std::unique_ptr<Locator>> locators;
        for (const Instance& at : which) {
            Solution* sol = qucs_s::fem::select(in, at);
            if (!sol) continue;
            const QString prefix = which.size() > 1 && !at.label.isEmpty() ? at.label + QStringLiteral(": ") : QString();
            if (args.contains(QLatin1String("at"))) {
                std::unique_ptr<Locator>& kept = locators[&sol->mesh()];
                if (!kept) kept = std::make_unique<Locator>(sol->mesh());
                const Locator& locator = *kept;
                for (const QJsonValue& v : args.value(QLatin1String("at")).toArray()) {
                    const QJsonArray p = v.toArray();
                    const QPointF point(p.at(0).toDouble(), p.at(1).toDouble());
                    for (const QString& text : items) {
                        // (name = expression: named so.)
                        const NamedExpression item = namedExpression(text);
                        QString why;
                        Dim dim;
                        const std::optional<double> value = evaluateAt(*sol, locator, item.expression, point, &why, &dim);
                        QJsonObject vo{{QStringLiteral("at"), p}};
                        if (items.size() > 1 || item.name != item.expression) vo.insert(QStringLiteral("name"), item.name);
                        if (!prefix.isEmpty()) vo.insert(QStringLiteral("solution"), at.label);
                        if (value) {
                            const DisplayUnit du = displayUnitOf(*sol, item.expression, unit, dim);
                            insertValue(&vo, du.name.isEmpty() ? formatQuantity(*value, dim)
                                                               : formatNumber((*value - du.offset) / du.scale, 6) + QLatin1Char(' ') + du.name,
                                        *value);
                        } else {
                            vo.insert(QStringLiteral("error"), why);
                            out.errors << why;
                        }
                        out.values.append(vo);
                    }
                }
                continue;
            }
            // Over domains or boundaries, or a global value - and a Derived
            // Values node's, each item in its order.
            QStringList plain;
            const auto evaluatePlain = [&plain, &over, &args, &unit, &sol, &at, &global, &out, &prefix] {
                if (plain.isEmpty()) return;
                FNode node;
                if (over.isEmpty()) {
                    node.type = QStringLiteral("global");
                } else {
                    node.type = args.value(QLatin1String("kind")).toString(QStringLiteral("integral"));
                    node.props.insert(QStringLiteral("level"), over);
                    node.props.insert(QStringLiteral("selection"),
                                      args.value(QLatin1String("selection")).toObject(QJsonObject{{QStringLiteral("all"), true}}));
                }
                node.props.insert(QStringLiteral("expression"), plain.join(QLatin1String("; ")));
                node.props.insert(QStringLiteral("unit"), unit);
                plain.clear();
                const DerivedResult r = evaluateDerived(*sol, node);
                for (const DerivedValue& v : r.values) {
                    if (over.isEmpty() && at.snapshot >= 0) global.push_back({at.point, v.name, int(out.values.size())});
                    QJsonObject one{{QStringLiteral("name"), prefix + v.name}};
                    insertValue(&one, v.text, v.value);
                    out.values.append(one);
                }
                if (!r.error.isEmpty()) out.errors << prefix + r.error;
                if (out.note.isEmpty()) out.note = r.note;
            };
            for (const QString& text : items) {
                const NamedExpression item = namedExpression(text);
                const FNode* derived = over.isEmpty() ? derivedOf(item.expression) : nullptr;
                if (derived == nullptr) {
                    plain << text;
                    continue;
                }
                evaluatePlain();
                // (Each named tag.name; one named as asked: "z = lp1.Z0_odd".)
                const QString only = item.expression.trimmed().section(QLatin1Char('.'), 1);
                const DerivedResult r = evaluateDerived(*sol, *derived);
                QStringList names;
                bool any = false;
                for (const DerivedValue& v : r.values) {
                    names << v.name;
                    if (!only.isEmpty() && v.name.compare(only, Qt::CaseInsensitive) != 0) continue;
                    any = true;
                    QString shown = v.text;
                    if (!unit.trimmed().isEmpty()) {
                        QString warning;
                        const DisplayUnit du = displayUnit(unit, v.dim, &warning);
                        if (!du.name.isEmpty()) shown = formatNumber((v.value - du.offset) / du.scale, 6) + QLatin1Char(' ') + du.name;
                        else if (!warning.isEmpty()) out.errors << prefix + tr("%1.%2: %3").arg(derived->tag, v.name, warning);
                    }
                    const QString name = !only.isEmpty() && item.name != item.expression ? item.name : derived->tag + QLatin1Char('.') + v.name;
                    QJsonObject one{{QStringLiteral("name"), prefix + name}};
                    insertValue(&one, shown, v.value);
                    out.values.append(one);
                }
                if (!r.error.isEmpty()) out.errors << prefix + tr("%1: %2").arg(derived->name(), r.error);
                else if (!any) out.errors << prefix + tr("%1 has no value %2: it has %3").arg(derived->name(), only, names.join(QStringLiteral(", ")));
                if (out.note.isEmpty()) out.note = r.note;
            }
            evaluatePlain();
        }
        // A global the same at each mode (state) of a point - a states
        // study's qw.Ee1, a mode step's wavelength - once per point.
        if (all && which.size() > 1 && mode <= 0) {
            std::map<std::pair<int, QString>, std::vector<int>> byPoint;
            for (const Global& g : global) byPoint[{g.point, g.name}].push_back(g.index);
            std::vector<char> dropped(std::size_t(out.values.size()), 0);
            bool any = false;
            for (const auto& [key, indices] : byPoint) {
                if (indices.size() < 2) continue;
                const double first = out.values[indices.front()].toObject().value(QStringLiteral("SI")).toDouble();
                bool same = true;
                for (int k : indices) same = same && out.values[k].toObject().value(QStringLiteral("SI")).toDouble() == first;
                if (!same) continue;
                QJsonObject one = out.values[indices.front()].toObject();
                const QString label = in.solutions[std::size_t(key.first)]->label;
                one.insert(QStringLiteral("name"), label.isEmpty() ? key.second : label + QStringLiteral(": ") + key.second);
                out.values[indices.front()] = one;
                for (std::size_t k = 1; k < indices.size(); ++k) dropped[std::size_t(indices[k])] = 1;
                any = true;
            }
            if (any) {
                QJsonArray kept;
                for (int k = 0; k < out.values.size(); ++k)
                    if (!dropped[std::size_t(k)]) kept.append(out.values[k]);
                out.values = kept;
                out.note = tr("a value the same at each %1 of a point is given once for the point; 'mode' (or 'state') takes one alone")
                               .arg(in.solutions.front()->quantumStates ? tr("state") : tr("mode"));
            }
        }
        return out;
    };
    if (args.contains(QLatin1String("mode")) || args.contains(QLatin1String("state")))
        if (const QString bad = modeAsked(*set, mode); !bad.isEmpty()) return errorResult(bad);
    Found found = evaluateIn(*set);
    // No study given and the first has not what it reads: the first
    // computed study that has.
    auto unknown = [](const Found& f) {
        if (f.errors.isEmpty()) return false;
        for (const QString& e : f.errors)
            if (!e.contains(QLatin1String("is not a parameter, a variable or a function"))) return false;
        for (const QJsonValue& v : f.values)
            if (v.toObject().contains(QLatin1String("SI"))) return false;
        return true;
    };
    if (study.trimmed().isEmpty() && unknown(found)) {
        const QString first = usedStudy.isEmpty() ? doc->studyTag(QString()) : usedStudy;
        bool replaced = false;
        for (const Node* st : doc->model().studies()) {
            if (st->tag == first) continue;
            const std::shared_ptr<SolutionSet> other = doc->solutions(st->tag);
            if (!other || other->solutions.empty()) continue;
            Found f = evaluateIn(*other);
            if (f.any && !unknown(f) && f.errors.isEmpty()) {
                found = f;
                usedStudy = st->tag;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            const Node* st = doc->model().find(first);
            for (QString& e : found.errors) e += tr(" (in %1, the first study: give 'study')").arg(st ? st->name() : first);
        }
    }
    QJsonObject o{{QStringLiteral("expression"), expression}};
    if (doc->solutionStale(usedStudy.isEmpty() ? study : usedStudy)) o.insert(QStringLiteral("note"), tr("the model changed since it was solved"));
    if (!usedStudy.isEmpty()) o.insert(QStringLiteral("study"), usedStudy);
    if (!found.note.isEmpty()) o.insert(QStringLiteral("note"), found.note);
    // (A constant's value as a bare number: its result's unit wrong -
    // 1.602e-19*semi.R integrated in µHz, not µA: the update check of 48d5fa8.)
    if (const QStringList bare = bareConstants(expression); !bare.isEmpty())
        o.insert(QStringLiteral("hint"), bare.join(QLatin1String("; ")));
    if (!found.solutions.isEmpty()) o.insert(QStringLiteral("solutions"), found.solutions);
    o.insert(QStringLiteral("values"), found.values);
    found.errors.removeDuplicates();
    if (!found.errors.isEmpty()) o.insert(QStringLiteral("error"), found.errors.join(QLatin1String("; ")));
    if (found.values.isEmpty()) return errorResult(found.errors.join(QLatin1String("; ")));
    // Measured against reference numbers, where some are given.
    if (args.contains(QLatin1String("reference"))) {
        QString why;
        if (!femAgainstReference(o, found.values, expression, args.value(QLatin1String("reference")), doc->getDocName(), &why)) return errorResult(why);
    }
    return jsonResult(o);
}

bool QucsControl::femAgainstReference(QJsonObject& o, const QJsonArray& values, const QString& expression, const QJsonValue& reference,
                                      const QString& model, QString* error)
{
    // Each value's reference, the difference and the difference in per
    // cent; the largest of them; references nothing answered to, said.
    QJsonObject want;
    QString why;
    const QString beside = model.isEmpty() ? QucsSettings.QucsWorkDir.absolutePath() : QFileInfo(model).absolutePath();
    if (!referenceNumbers(reference, beside, &want, &why)) {
        *error = why;
        return false;
    }
    double worst = 0;
    QString worstName;
    int matched = 0;
    QStringList unmatched;
    o.insert(QStringLiteral("values"), valuesAgainst(values, want, expression, &worst, &worstName, &matched, &unmatched));
    QJsonObject against{{QStringLiteral("references"), want.size()}, {QStringLiteral("values measured"), matched}};
    // Each reference row left over, by name, where some did match: the
    // answer said only how many.
    if (matched > 0)
        for (const QString& name : std::as_const(unmatched))
            if (!name.isEmpty())
                ignoredForCall(name, tr("a reference no value of this call answers to (its values: %1)")
                                         .arg(namesOfValues(values, expression)));
    if (matched == 0)
        against.insert(QStringLiteral("none matched"),
                       tr("No value's name is among the references (%1): a value is named by 'name = expression', a Derived "
                          "Values node names its own, and one number alone is taken for one value whatever it is named.")
                           .arg(QStringList(want.keys()).join(QStringLiteral(", "))));
    else if (!worstName.isEmpty())
        against.insert(QStringLiteral("largest difference"),
                       tr("%1, %2 % of its reference").arg(worstName).arg(worst * 100, 0, 'g', 4));
    o.insert(QStringLiteral("against the reference"), against);
    return true;
}

namespace {

// \a text (a length, an expression of the parameters) divided by \a factor:
// the number itself where it is one, else the expression over it.
QString dividedBy(const QString& text, double factor)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return trimmed;
    bool number = false;
    if (const double value = trimmed.toDouble(&number); number) return formatNumber(value / factor, 6);
    return QStringLiteral("(%1)/%2").arg(trimmed, formatNumber(factor, 6));
}

// Every size \a m's mesh is given, divided by \a factor, and every count of
// elements multiplied by it: the mesh's own largest element (\a h0 as it
// stands, whatever says it) and, under it, each Size feature's, a Layered
// Region's lateral sizes and its elements across a layer, a Distribution's
// number of elements. Dividing the mesh's own alone left a mesh whose
// local sizes set it almost as it was - 34,373 triangles to 37,450 at a
// factor of four in a check - and the answer then called
// values that could not move "converged". Each size it set, by name.
QJsonObject refineMesh(Model& m, const Node& meshWas, double h0, double hmin0, double factor)
{
    QJsonObject set;
    Node* mesh = m.find(m.mesh().tag);
    if (mesh == nullptr) return set;
    // The whole node as it was, its features with it: each factor divides
    // the sizes the model began with, not the ones the mesh before it was
    // given. Restoring the node's own properties alone had the second mesh
    // divide the first's again - 0.05 to 0.025 to 0.00625 at two and four
    // - so the steps compounded and came out uneven, and the model was left
    // holding the finest one's.
    *mesh = meshWas;
    const bool wasCustom = meshWas.props.value(QLatin1String("custom")).toBool();
    // (Not custom before: the other fields may hold what an earlier try
    // left there, which turning it on would suddenly apply - the preset's
    // are meant. Custom: its own hmin divided too, or it clamps the rest.)
    for (const char* key : {"hmin", "growth", "curvature", "narrow"})
        if (!wasCustom) mesh->props.remove(QLatin1String(key));
    mesh->props.insert(QStringLiteral("custom"), true);
    mesh->props.insert(QStringLiteral("hmax"), formatNumber(h0 / factor, 6));
    set.insert(QStringLiteral("hmax"), mesh->props.value(QLatin1String("hmax")));
    // The smallest element divided too, whatever says it - the preset's,
    // or the node's own. It is a floor: left where it was, it holds the
    // finer meshes back and the steps come out uneven (138k to 360k
    // unknowns at twice, then 4.47M at four times - where each halving
    // should give about four).
    if (hmin0 > 0 && hmin0 / factor < h0 / factor) {
        mesh->props.insert(QStringLiteral("hmin"), formatNumber(hmin0 / factor, 6));
        set.insert(QStringLiteral("hmin"), mesh->props.value(QLatin1String("hmin")));
    }
    const std::function<void(Node&)> under = [&](Node& n) {
        for (Node& c : n.children) {
            const QString named = c.tag.isEmpty() ? c.type : c.tag;
            if (c.type == QLatin1String("mesh/size") || c.type == QLatin1String("mesh/layered"))
                for (const char* key : {"hmax", "hlateral", "hwall"})
                    if (const QString was = c.props.value(QLatin1String(key)).toString(); !was.trimmed().isEmpty()) {
                        c.props.insert(QLatin1String(key), dividedBy(was, factor));
                        set.insert(named + QLatin1Char('.') + QLatin1String(key), c.props.value(QLatin1String(key)));
                    }
            if (c.type == QLatin1String("mesh/distribution") || c.type == QLatin1String("mesh/layered"))
                if (c.props.contains(QLatin1String("count"))) {
                    const int count = c.props.value(QLatin1String("count")).toInt();
                    if (count > 0) {
                        c.props.insert(QStringLiteral("count"), std::clamp(qRound(count * factor), 1, 100000));
                        set.insert(named + QStringLiteral(".count"), c.props.value(QLatin1String("count")));
                    }
                }
            under(c);
        }
    };
    under(*mesh);
    return set;
}

} // namespace

// Mesh convergence in one call: the study solved at the mesh as it is and
// at finer ones, and how far the values watched moved between them (the VCSEL threshold, the laser currents and the a_box wall
// error each needed a hand-written loop). The mesh node is put back as it
// was, whatever happens.
void QucsControl::femConverge(const QJsonObject& args, const Done& done)
{
    // A count of nought is either a refusal or means none, and it used to
    // mean neither: it was clamped in silence, so 'timeout': 0 waited a
    // second and the solve ran on. Asked
    // before anything else, so the answer is about the argument.
    if (args.contains(QLatin1String("timeout")) && args.value(QLatin1String("timeout")).toInt(-1) < 1)
        return done(errorResult(tr("'timeout' is how many seconds each solve is waited for, 1 or more (600 when not given): "
                                   "%1 waits for none, which is no convergence study.")
                                    .arg(args.value(QLatin1String("timeout")).toInt(-1))));
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (fem3DocumentFor(args, &error) != nullptr || !error.isEmpty())
        return done(errorResult(error.isEmpty() ? tr("fem_converge checks 2D models alone yet: a 3D model's mesh is refined by its Size and Distribution nodes (fem_edit), and solved again.") : error));
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return done(errorResult(error));
    // Refined where the error is, until the values settle: a job of the model's
    // own, its node and page (qucscontrol_fem_adapt.cpp).
    // ("action" result and keep are the adaptive check's: given alone they ran a
    // whole uniform study, or asked for its values.)
    const QString action = args.value(QLatin1String("action")).toString().trimmed();
    const bool adaptiveAction = action == QLatin1String("result") || action == QLatin1String("keep");
    const QString method = args.value(QLatin1String("method")).toString(adaptiveAction ? QStringLiteral("adaptive") : QStringLiteral("uniform")).trimmed();
    if (method == QLatin1String("adaptive")) return femConvergeAdaptive(doc, args, done);
    if (method != QLatin1String("uniform")) return done(errorResult(tr("'method' is uniform or adaptive, not \"%1\".").arg(method)));
    if (args.contains(QLatin1String("action")))
        return done(errorResult(tr("'action' is the adaptive check's (\"method\": \"adaptive\"): the uniform method runs its meshes and keeps nothing.")));
    QStringList watched;
    for (const QJsonValue& v : args.value(QLatin1String("values")).toArray())
        if (const QString e = v.toString().trimmed(); !e.isEmpty()) watched << e;
    if (watched.isEmpty())
        return done(errorResult(tr("'values' are what is watched, as fem_evaluate takes them (es.C11, emw.neff, ec.R, a Derived "
                                   "Values node's lp1.Z0): give at least one.")));
    if (watched.size() > 20) return done(errorResult(tr("'values': 20 at most (%1 given).").arg(watched.size())));
    // The element size divided by each: 2 (one finer mesh) unless given.
    QList<double> finer;
    const QJsonArray asked = args.value(QLatin1String("refine")).toArray();
    for (const QJsonValue& v : asked) {
        const double f = v.toDouble(0);
        if (!(f > 1 && f <= 100))
            return done(errorResult(tr("'refine' are the factors the element size is divided by, each above 1 and at most 100 "
                                       "([2], [2, 4]).")));
        finer << f;
    }
    if (finer.isEmpty()) finer << 2.0;
    if (finer.size() > 5) return done(errorResult(tr("'refine': 5 meshes at most (%1 given).").arg(finer.size())));
    const double tolerance = args.contains(QLatin1String("tolerance")) ? args.value(QLatin1String("tolerance")).toDouble(-1) : 0.01;
    if (!(tolerance > 0 && tolerance < 1))
        return done(errorResult(tr("'tolerance' is the relative change that counts as converged, above 0 and below 1 (0.01 is 1 %).")));
    // The mesh as it is: its largest element, whatever says it (the preset,
    // or 'hmax' where it is customized), in the geometry's unit.
    const GeometryBuild& built = doc->geometry();
    if (!built.topology)
        return done(errorResult(tr("%1 has no geometry yet: fem_build builds it (and says what stopped it).").arg(titleOf(doc))));
    QString why;
    const qucs_s::fem::MeshSizes sizes = qucs_s::fem::meshSizes(doc->model(), *doc->parameters(), *built.topology, &why);
    if (!(sizes.hmax > 0))
        return done(errorResult(tr("The mesh's element size could not be read: %1").arg(why.isEmpty() ? tr("it is not a number") : why)));

    // Each mesh in turn: set, solved, the values read; the mesh node put
    // back at the end.
    struct Run {
        QucsControl* control;
        QPointer<MultiphysicsDoc> doc;
        QString study;
        QStringList watched;
        QList<double> finer;      // the factors, the first mesh as it is
        double h0 = 0;            // the largest element now (geometry's unit)
        double hmin0 = 0;         // and the smallest, whatever says it
        double tolerance = 0.01;
        int timeout = 600;
        std::optional<FNode> meshWas;   // the mesh node and its features, as they were
        bool changed = false;     // whether the model was changed by us
        bool wasChanged = false;  // whether the model had unsaved changes before
        QJsonObject sizes;        // the sizes the last refinement set, by name
        QJsonArray steps;
        Done done;
        QucsControl::Running call;   // the convergence, as it began: its solves its own
        bool cancelled = false;       // by its client: no mesh after the one solved
        int stop = 0;
    };
    const auto run = std::make_shared<Run>();
    run->control = this;
    run->call = running();
    run->stop = stoppable(run->call, [run] { run->cancelled = true; });
    run->doc = doc;
    run->study = args.value(QLatin1String("study")).toString();
    run->watched = watched;
    run->finer = finer;
    run->h0 = sizes.hmax;
    run->hmin0 = sizes.hmin;
    run->tolerance = tolerance;
    run->timeout = waitsFor(QStringLiteral("fem_solve"), args);
    if (const Node* mesh = doc->model().find(doc->model().mesh().tag)) run->meshWas = *mesh;
    run->wasChanged = doc->getDocChanged();
    run->done = done;

    // The mesh node put back as it was, and the answer given.
    const auto finish = std::make_shared<std::function<void(const QJsonObject&)>>([run](const QJsonObject& answer) {
        if (run->doc && run->changed && run->meshWas) {
            Model m = run->doc->model();
            if (Node* mesh = m.find(m.mesh().tag)) *mesh = *run->meshWas;
            run->doc->setModel(m, tr("Mesh as it was"));
            // (The model holds what it held: as unsaved as it was before.)
            run->doc->setDocChanged(run->wasChanged);
        }
        run->control->stopped(run->stop);
        run->done(answer);
    });
    // One step: mesh i (0: as it is), solved, the values read, then i + 1.
    const auto step = std::make_shared<std::function<void(int)>>();
    *step = [run, step, finish](int i) {
        if (!run->doc) return (*finish)(errorResult(tr("The model was closed.")));
        if (run->cancelled) return (*finish)(errorResult(tr("Cancelled by the client.")));
        run->control->jobStep(run->call, i, int(run->finer.size()) + 1);
        MultiphysicsDoc* d = run->doc;
        const double factor = i == 0 ? 1.0 : run->finer.at(i - 1);
        const double h = run->h0 / factor;
        if (i > 0) {
            // Every size divided by the factor, local ones with the mesh's
            // own: the preset's other sizes stay as the preset has them.
            Model m = d->model();
            if (m.find(m.mesh().tag) == nullptr) return (*finish)(errorResult(tr("The model has no mesh node.")));
            if (!run->meshWas) return (*finish)(errorResult(tr("The model has no mesh node.")));
            run->sizes = refineMesh(m, *run->meshWas, run->h0, run->hmin0, factor);
            run->changed = true;
            d->setModel(m, tr("Mesh refined %1 times").arg(formatNumber(factor, 4)));
        }
        QJsonObject solve{{QStringLiteral("path"), d->getDocName()}, {QStringLiteral("timeout"), run->timeout}};
        if (!run->study.isEmpty()) solve.insert(QStringLiteral("study"), run->study);
        run->control->callToolWithin(run->call, QStringLiteral("fem_solve"), solve, [run, step, finish, i, h, factor](const QJsonObject& solved) {
            if (!run->doc) return (*finish)(errorResult(tr("The model was closed.")));
            const QJsonObject report = QJsonDocument::fromJson(textOf(solved).toUtf8()).object();
            if (solved.value(QLatin1String("isError")).toBool())
                return (*finish)(errorResult(tr("At the %1 (largest element %2): %3")
                                                 .arg(i == 0 ? tr("mesh as it is") : tr("mesh %1 times finer").arg(formatNumber(factor, 4)),
                                                      formatNumber(h, 6), textOf(solved))));
            QJsonObject at{{QStringLiteral("mesh"), i == 0 ? tr("as it is") : tr("%1 times finer").arg(formatNumber(factor, 4))},
                           {QStringLiteral("largest element"), formatNumber(h, 6)},
                           {QStringLiteral("triangles"), report.value(QLatin1String("triangles"))},
                           {QStringLiteral("unknowns"), report.value(QLatin1String("unknowns"))},
                           {QStringLiteral("seconds"), report.value(QLatin1String("seconds"))}};
            // What was set for this mesh, by name: the mesh's own largest
            // element and every local size with it.
            if (i > 0 && !run->sizes.isEmpty()) at.insert(QStringLiteral("sizes set"), run->sizes);
            QJsonObject values;
            for (const QString& expression : run->watched) {
                QJsonObject ask{{QStringLiteral("path"), run->doc->getDocName()}, {QStringLiteral("expression"), expression}};
                if (!run->study.isEmpty()) ask.insert(QStringLiteral("study"), run->study);
                const QJsonObject answer = run->control->femEvaluate(ask);
                if (answer.value(QLatin1String("isError")).toBool()) {
                    values.insert(expression, QJsonObject{{QStringLiteral("error"), textOf(answer)}});
                    continue;
                }
                const QJsonArray got = QJsonDocument::fromJson(textOf(answer).toUtf8()).object().value(QLatin1String("values")).toArray();
                for (const QJsonValue& v : got) {
                    const QJsonObject one = v.toObject();
                    const QString name = got.size() == 1 ? expression
                                                         : expression + QLatin1Char(' ') + one.value(QLatin1String("name")).toString();
                    QJsonObject kept{{QStringLiteral("value"), one.value(QLatin1String("value"))}};
                    // (No 'SI' for a value that is inf or nan: left out here
                    // too, so the step is not read as a 0.)
                    if (one.contains(QLatin1String("SI"))) kept.insert(QStringLiteral("SI"), one.value(QLatin1String("SI")));
                    values.insert(name, kept);
                }
            }
            at.insert(QStringLiteral("values"), values);
            run->steps.append(at);
            if (i + 1 <= run->finer.size()) return (*step)(i + 1);
            // Done: how far each value moved from one mesh to the next.
            QJsonObject moved;
            QStringList notConverged;
            double worst = 0;
            const QJsonObject last = run->steps.last().toObject().value(QLatin1String("values")).toObject();
            const QJsonObject before = run->steps.at(run->steps.size() - 2).toObject().value(QLatin1String("values")).toObject();
            for (auto it = last.begin(); it != last.end(); ++it) {
                if (!it.value().toObject().contains(QLatin1String("SI")) || !before.value(it.key()).toObject().contains(QLatin1String("SI")))
                    continue;
                const double now = it.value().toObject().value(QLatin1String("SI")).toDouble();
                const double was = before.value(it.key()).toObject().value(QLatin1String("SI")).toDouble();
                const double by = now - was;
                const double relative = was == 0 ? (now == 0 ? 0 : qInf()) : std::abs(by / was);
                QJsonObject m{{QStringLiteral("at the finest"), now}, {QStringLiteral("at the mesh before"), was},
                              {QStringLiteral("changed by"), by}};
                if (std::isfinite(relative)) m.insert(QStringLiteral("changed by %"), std::round(relative * 1e6) / 1e4);
                m.insert(QStringLiteral("converged"), std::isfinite(relative) && relative <= run->tolerance);
                moved.insert(it.key(), m);
                if (std::isfinite(relative)) worst = std::max(worst, relative);
                if (!(std::isfinite(relative) && relative <= run->tolerance)) notConverged << it.key();
            }
            // How much finer the finest mesh really is. Where it hardly
            // grew, the values could not move whatever the mesh does to
            // them, so nothing was shown and "converged" would be a word
            // for an experiment that did not happen.
            const double was = run->steps.at(run->steps.size() - 2).toObject().value(QLatin1String("unknowns")).toDouble();
            const double now = run->steps.last().toObject().value(QLatin1String("unknowns")).toDouble();
            const double grew = was > 0 ? now / was : 0;
            const bool finer = grew >= 1.5;
            // Nothing to compare - every value failed to evaluate at both
            // meshes - is not convergence either: the answer said
            // "converged" of an empty table.
            const bool compared = !moved.isEmpty();
            QJsonObject answer{{QStringLiteral("study"), run->study.isEmpty() ? tr("the first") : run->study},
                               {QStringLiteral("meshes"), run->steps},
                               {QStringLiteral("between the last two meshes"), moved},
                               {QStringLiteral("tolerance"), run->tolerance},
                               {QStringLiteral("the finest mesh"),
                                // (The words spelled out: "%n size(s)" is
                                // written as that until a translation gives
                                // it plural forms, and this is read.)
                                tr("%1 times the unknowns of the one before, %2 %3 divided")
                                    .arg(formatNumber(grew, 3)).arg(run->sizes.size())
                                    .arg(run->sizes.size() == 1 ? tr("size") : tr("sizes"))},
                               {QStringLiteral("converged"), compared && finer && notConverged.isEmpty()}};
            if (!compared)
                answer.insert(QStringLiteral("not shown"),
                              tr("No value could be compared between the last two meshes: each of %1 failed to evaluate (the "
                                 "meshes above say why). 'converged' is false because nothing was measured.")
                                  .arg(run->watched.join(QStringLiteral(", "))));
            else if (!finer)
                answer.insert(QStringLiteral("not shown"),
                              tr("The finest mesh has only %1 times the unknowns of the one before, so the values could not move "
                                 "much whatever the mesh does to them: nothing is shown either way, and 'converged' is false "
                                 "because the question was not put. Every size the mesh is given was divided (%2 of them), so what "
                                 "holds this mesh is something else - the geometry's own small features through the preset's "
                                 "curvature and narrow-region settings, or a count already fine. Refine further ('refine' with a "
                                 "larger factor), or set the mesh by hand and solve twice.")
                                  .arg(formatNumber(grew, 3)).arg(run->sizes.size()));
            else if (!notConverged.isEmpty())
                answer.insert(QStringLiteral("not converged"),
                              tr("%1 moved more than %2 % between the last two meshes (the largest move %3 %): refine further "
                                 "('refine' with a larger factor) to see where it settles.")
                                  .arg(notConverged.join(QStringLiteral(", "))).arg(run->tolerance * 100, 0, 'g', 3)
                                  .arg(worst * 100, 0, 'g', 3));
            answer.insert(QStringLiteral("mesh"),
                          tr("The mesh node holds what it held before this call (and the model is as unsaved as it was); each finer "
                             "mesh had every size it is given divided by the factor - its own largest element, each Size "
                             "feature's, a Layered Region's lateral sizes, and the counts of elements multiplied - the preset's "
                             "other sizes kept. The %1 steps it took "
                             "are in Edit > Undo. The solution kept is the finest mesh's, so the model counts as changed since it "
                             "was solved: fem_solve solves the mesh as it is again.")
                              .arg(run->finer.size() + 1));
            (*finish)(jsonResult(answer));
        });
    };
    (*step)(0);
}

namespace {

// A 2D model's ruler: its ends, its length and its run across and up, its
// angle from the x axis (counterclockwise, degrees) - the geometry's unit,
// as a layout's ruler is said (nine figures).
QJsonObject modelRulerJson(const QLineF& r)
{
    const auto figures = [](double v) { return QString::number(v, 'g', 9).toDouble(); };
    const QPointF d = r.p2() - r.p1();
    double angle = std::atan2(d.y(), d.x()) * 180 / M_PI;
    if (angle < 0) angle += 360;
    return {{QStringLiteral("from"), QJsonArray{figures(r.p1().x()), figures(r.p1().y())}},
            {QStringLiteral("to"), QJsonArray{figures(r.p2().x()), figures(r.p2().y())}},
            {QStringLiteral("length"), figures(r.length())},
            {QStringLiteral("across"), figures(d.x())},
            {QStringLiteral("up"), figures(d.y())},
            {QStringLiteral("angle"), std::round(angle * 1000) / 1000}};
}

// A 3D model's ruler: its ends, its length and its run along x, y and z -
// the geometry's unit, nine figures.
QJsonObject model3RulerJson(const View3D::Ruler& r)
{
    const auto figures = [](double v) { return QString::number(v, 'g', 9).toDouble(); };
    const qucs_s::fem::Vec3 d = r.to - r.from;
    return {{QStringLiteral("from"), QJsonArray{figures(r.from.x), figures(r.from.y), figures(r.from.z)}},
            {QStringLiteral("to"), QJsonArray{figures(r.to.x), figures(r.to.y), figures(r.to.z)}},
            {QStringLiteral("length"), figures(r.length())},
            {QStringLiteral("dx"), figures(d.x)},
            {QStringLiteral("dy"), figures(d.y)},
            {QStringLiteral("dz"), figures(d.z)}};
}

} // namespace

QJsonObject QucsControl::femPlot(const QJsonObject& args)
{
    QString error;
    const bool penAsked = args.contains(QLatin1String("pen")) || args.contains(QLatin1String("drawings")) || args.contains(QLatin1String("addressed"));
    const bool rulersAsked = args.contains(QLatin1String("rulers"));
    // (A 3D model's: Multiphysics 3D's - its pen below, as a 2D model's.)
    Multiphysics3DDoc* three = fem3DocumentFor(args, &error);
    if (three && !penAsked && !rulersAsked && three->view()->drawing().isEmpty() && !three->view()->penActive() && three->view()->rulers().isEmpty())
        return fem3Plot(three, args);
    if (!three && !error.isEmpty()) return errorResult(error);
    // The pen's arguments checked before anything is done, as show_picture
    // checks them.
    const QJsonValue pen = args.value(QLatin1String("pen"));
    if (args.contains(QLatin1String("pen")) && !pen.isBool())
        return errorResult(tr("'pen' is true (the user's pen taken up: a drag on the Graphics view draws on the model) or false (put down)."));
    const QString drawings = args.value(QLatin1String("drawings")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("drawings")) && drawings != QLatin1String("clear"))
        return errorResult(tr("'drawings' is clear: what the pen drew on the model taken away (the pen's Undo gives it back)."));
    const QJsonValue addressed = args.value(QLatin1String("addressed"));
    const bool addressedNone = addressed.isString() && addressed.toString().trimmed().compare(QLatin1String("none"), Qt::CaseInsensitive) == 0;
    QList<int> addressedIds;
    if (args.contains(QLatin1String("addressed")) && !addressedNone) {
        bool good = addressed.isArray() && !addressed.toArray().isEmpty();
        for (const QJsonValue& v : addressed.toArray()) {
            good = good && v.isDouble() && v.toDouble() == std::floor(v.toDouble()) && v.toDouble() >= 1 && v.toDouble() <= 1e9;
            if (good) addressedIds << v.toInt();
        }
        if (!good)
            return errorResult(tr("'addressed' is a list of the pen's stroke numbers, as read_drawings numbers them (marked dealt with: faded, and "
                                  "left out of what a prompt tells), or none."));
    }
    if (three) return fem3PlotPen(three, args, penAsked, addressedIds, addressedNone);
    // Rulers added - each end snapped as a ruler's drag snaps it, to a
    // corner or edge of the geometry within a few pixels - or taken away.
    const QJsonValue rulers = args.value(QLatin1String("rulers"));
    const bool clearRulers = rulers.isString() && rulers.toString().trimmed().compare(QLatin1String("clear"), Qt::CaseInsensitive) == 0;
    QList<QLineF> newRulers;
    if (rulersAsked && !clearRulers) {
        bool good = rulers.isArray() && !rulers.toArray().isEmpty();
        for (const QJsonValue& r : rulers.toArray()) {
            const QJsonArray a = r.toArray();
            good = good && a.size() == 4 && a.at(0).isDouble() && a.at(1).isDouble() && a.at(2).isDouble() && a.at(3).isDouble();
            if (good) newRulers << QLineF(a.at(0).toDouble(), a.at(1).toDouble(), a.at(2).toDouble(), a.at(3).toDouble());
        }
        if (!good)
            return errorResult(tr("'rulers' is a list of [x1, y1, x2, y2] in the geometry's unit - a ruler from each first point to its "
                                  "second - or clear."));
    }
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return errorResult(error);
    GraphicsView* view = doc->view();
    if (!addressedIds.isEmpty()) {
        QStringList missing, there;
        for (const int id : std::as_const(addressedIds))
            if (view->drawing().find(GraphicsView::penPart(), id) == nullptr) missing << QString::number(id);
        if (!missing.isEmpty()) {
            for (const qucs_s::markup::Stroke& s : view->drawing().strokes()) there << QString::number(s.id);
            return errorResult(tr("The model has no stroke %1 (its strokes: %2).")
                                   .arg(missing.join(QStringLiteral(", ")), there.isEmpty() ? tr("none") : there.join(QStringLiteral(", "))));
        }
    }
    // What to show, then the pen: what the strokes are read against is what
    // the view shows once the call is done.
    const bool showAsked = args.contains(QLatin1String("plot")) || args.contains(QLatin1String("expression")) || args.contains(QLatin1String("show"))
                           || args.contains(QLatin1String("step"));
    if (!newRulers.isEmpty() && !view->topology() && !view->mesh())
        return errorResult(tr("Nothing is built to measure: build the geometry first (fem_solve, or the panel's Build All)."));
    QJsonObject o;
    if (showAsked || !(penAsked || rulersAsked)) {
        const QJsonObject shown = femPlotShown(doc, args);
        if (!penAsked && !rulersAsked && view->drawing().isEmpty() && !view->penActive() && view->rulers().isEmpty()) return shown;
        if (shown.value(QLatin1String("isError")).toBool()) return shown;
        o = QJsonDocument::fromJson(shown.value(QLatin1String("content")).toArray().at(0).toObject().value(QLatin1String("text")).toString().toUtf8()).object();
    } else {
        a_app->DocumentTab->setCurrentWidget(doc);
        o.insert(QStringLiteral("model"), titleOf(doc));
    }
    QStringList done;
    if (drawings == QLatin1String("clear"))
        done << (view->clearDrawing() ? tr("what the pen drew taken away (the pen's Undo gives it back)") : tr("nothing was drawn to take away"));
    if (!addressedIds.isEmpty()) {
        done << tr("%n stroke(s) marked addressed: drawn faded, and left out of what a prompt tells", "", view->setAddressed(addressedIds, true));
    } else if (addressedNone) {
        QList<int> all;
        for (const qucs_s::markup::Stroke& s : view->drawing().strokes()) all << s.id;
        done << tr("%n stroke(s) no longer marked addressed", "", view->setAddressed(all, false));
    }
    if (pen.isBool()) {
        doc->penButton()->setChecked(pen.toBool());
        done << (pen.toBool() ? tr("the pen taken up") : tr("the pen put down"));
    }
    if (clearRulers) done << (view->clearRulers() ? tr("the rulers taken away") : tr("there were no rulers to take away"));
    if (!newRulers.isEmpty()) {
        for (const QLineF& r : std::as_const(newRulers)) view->addRuler(QLineF(view->snapped(r.p1()), view->snapped(r.p2())));
        done << tr("%n ruler(s) drawn, each end snapped to a corner or edge within a few pixels as the view is zoomed", "", int(newRulers.size()));
    }
    if (!done.isEmpty()) o.insert(QStringLiteral("done"), done.join(QStringLiteral("; ")));
    o.insert(QStringLiteral("pen"), view->penActive() ? tr("taken up: a drag on the Graphics view draws on the model (Escape puts it down)")
                                                      : tr("put down: the toolbar's pen takes it up"));
    // What the user drew, read stroke by stroke against the geometry and
    // the color map shown - the latest 40.
    if (!view->drawing().isEmpty()) {
        insertDrawings(o, doc->readDrawing(false));
        o.insert(QStringLiteral("measures"), tr("the geometry's unit (%1), y up; domains, boundaries and points by the numbers the model's selections use")
                                                 .arg(doc->unitName().isEmpty() ? tr("none built") : doc->unitName()));
    } else {
        o.insert(QStringLiteral("drawings"), tr("nothing is drawn on the model"));
    }
    // The rulers there, the user's or Claude's.
    QJsonArray measured;
    for (const QLineF& r : view->rulers())
        if (r.length() > 0) measured.append(modelRulerJson(r));
    if (!measured.isEmpty()) {
        o.insert(QStringLiteral("rulers"), measured);
        o.insert(QStringLiteral("rulers measure"), tr("the geometry's unit (%1), y up").arg(doc->unitName().isEmpty() ? tr("none built") : doc->unitName()));
    }
    return jsonResult(o);
}

QJsonObject QucsControl::fem3PlotPen(Multiphysics3DDoc* doc, const QJsonObject& args, bool penAsked, const QList<int>& addressedIds, bool addressedNone)
{
    View3D* view = doc->view();
    // Rulers added - from each first point to its second, in the geometry's
    // unit, as given - or taken away.
    const bool rulersAsked = args.contains(QLatin1String("rulers"));
    const QJsonValue rulers = args.value(QLatin1String("rulers"));
    const bool clearRulers = rulers.isString() && rulers.toString().trimmed().compare(QLatin1String("clear"), Qt::CaseInsensitive) == 0;
    QList<View3D::Ruler> newRulers;
    if (rulersAsked && !clearRulers) {
        bool good = rulers.isArray() && !rulers.toArray().isEmpty();
        for (const QJsonValue& r : rulers.toArray()) {
            const QJsonArray a = r.toArray();
            good = good && a.size() == 6;
            for (int i = 0; good && i < 6; ++i) good = a.at(i).isDouble() && std::isfinite(a.at(i).toDouble());
            if (good)
                newRulers << View3D::Ruler{qucs_s::fem::Vec3{a.at(0).toDouble(), a.at(1).toDouble(), a.at(2).toDouble()},
                                           qucs_s::fem::Vec3{a.at(3).toDouble(), a.at(4).toDouble(), a.at(5).toDouble()}};
        }
        if (!good)
            return errorResult(tr("'rulers' is, for a 3D model, a list of [x1, y1, z1, x2, y2, z2] in the geometry's unit - a ruler from each "
                                  "first point to its second - or clear."));
        // (A ruler of no length measures nothing: a drag of none is let go;
        // one longer than a number holds says nothing.)
        for (const View3D::Ruler& r : std::as_const(newRulers)) {
            const double length = r.length();
            if (r.from.x == r.to.x && r.from.y == r.to.y && r.from.z == r.to.z)
                return errorResult(tr("'rulers': a ruler's two ends are the same point (%1, %2, %3) - it would measure nothing.")
                                       .arg(r.from.x)
                                       .arg(r.from.y)
                                       .arg(r.from.z));
            if (!std::isfinite(length)) return errorResult(tr("'rulers': a ruler's two ends are too far apart to measure."));
            if (!r.measurable()) return errorResult(tr("'rulers': a ruler's two ends are too close to measure."));
        }
    }
    if (!newRulers.isEmpty() && !doc->geometry().topology)
        return errorResult(tr("Nothing is built to measure: build the geometry first (fem_solve, or the panel's Build All)."));
    if (!addressedIds.isEmpty()) {
        QStringList missing, there;
        for (const int id : addressedIds)
            if (view->drawing().find(View3D::penPart(), id) == nullptr) missing << QString::number(id);
        if (!missing.isEmpty()) {
            for (const qucs_s::markup::Stroke& s : view->drawing().strokes()) there << QString::number(s.id);
            return errorResult(tr("The model has no stroke %1 (its strokes: %2).")
                                   .arg(missing.join(QStringLiteral(", ")), there.isEmpty() ? tr("none") : there.join(QStringLiteral(", "))));
        }
    }
    // What to show first - anything asked besides the pen -, so that the
    // strokes are read against what the view shows once the call is done.
    bool showAsked = false;
    for (auto it = args.begin(); it != args.end() && !showAsked; ++it)
        showAsked = !QStringList{QStringLiteral("path"), QStringLiteral("pen"), QStringLiteral("drawings"), QStringLiteral("addressed"),
                                 QStringLiteral("rulers")}
                         .contains(it.key());
    QJsonObject o;
    if (showAsked || !(penAsked || rulersAsked)) {
        const QJsonObject shown = fem3Plot(doc, args);
        if (shown.value(QLatin1String("isError")).toBool()) return shown;
        o = QJsonDocument::fromJson(shown.value(QLatin1String("content")).toArray().at(0).toObject().value(QLatin1String("text")).toString().toUtf8()).object();
    } else {
        a_app->DocumentTab->setCurrentWidget(doc);
        o.insert(QStringLiteral("model"), titleOf(doc));
    }
    QStringList done;
    if (args.value(QLatin1String("drawings")).toString().trimmed().toLower() == QLatin1String("clear"))
        done << (view->clearDrawing() ? tr("what the pen drew taken away (the pen's Undo gives it back)") : tr("nothing was drawn to take away"));
    if (!addressedIds.isEmpty()) {
        done << tr("%n stroke(s) marked addressed: drawn faded, and left out of what a prompt tells", "", view->setAddressed(addressedIds, true));
    } else if (addressedNone) {
        QList<int> all;
        for (const qucs_s::markup::Stroke& s : view->drawing().strokes()) all << s.id;
        done << tr("%n stroke(s) no longer marked addressed", "", view->setAddressed(all, false));
    }
    if (const QJsonValue pen = args.value(QLatin1String("pen")); pen.isBool()) {
        doc->penButton()->setChecked(pen.toBool());
        done << (pen.toBool() ? tr("the pen taken up") : tr("the pen put down"));
    }
    if (clearRulers) done << (view->clearRulers() ? tr("the rulers taken away") : tr("there were no rulers to take away"));
    if (!newRulers.isEmpty()) {
        for (const View3D::Ruler& r : std::as_const(newRulers)) view->addRuler(r);
        done << tr("%n ruler(s) drawn, from each first point to its second as given", "", int(newRulers.size()));
    }
    if (!done.isEmpty()) o.insert(QStringLiteral("done"), done.join(QStringLiteral("; ")));
    o.insert(QStringLiteral("pen"), view->penActive() ? tr("taken up: a drag on the 3D view draws on the model, laid on its faces (Escape puts it down)")
                                                      : tr("put down: the view bar's pen takes it up"));
    // What the user drew, read where each stroke lay on the model.
    if (!view->drawing().isEmpty()) {
        insertDrawings(o, doc->readDrawing(false));
        o.insert(QStringLiteral("measures"), tr("the geometry's unit (%1), x y z; boundaries and domains by the numbers the model's selections use, read "
                                                "where each point lay on the model as it was drawn")
                                                 .arg(doc->geometryUnit().isEmpty() ? tr("none built") : doc->geometryUnit()));
    } else {
        o.insert(QStringLiteral("drawings"), tr("nothing is drawn on the model"));
    }
    // The rulers there, the user's or Claude's.
    QJsonArray measured;
    for (const View3D::Ruler& r : view->rulers())
        if (r.length() > 0) measured.append(model3RulerJson(r));
    if (!measured.isEmpty()) {
        o.insert(QStringLiteral("rulers"), measured);
        o.insert(QStringLiteral("rulers measure"), tr("the geometry's unit (%1), x y z").arg(doc->geometryUnit().isEmpty() ? tr("none built") : doc->geometryUnit()));
    }
    return jsonResult(o);
}

QJsonObject QucsControl::femPlotShown(MultiphysicsDoc* doc, const QJsonObject& args)
{
    QString error;
    a_app->DocumentTab->setCurrentWidget(doc);
    const QString show = args.value(QLatin1String("show")).toString();
    if (show == QLatin1String("geometry")) {
        doc->showGeometry();
        return jsonResult(QJsonObject{{QStringLiteral("shown"), tr("the geometry (screenshot takes a picture)")}});
    }
    if (show == QLatin1String("mesh")) {
        doc->showMesh();
        return jsonResult(QJsonObject{{QStringLiteral("shown"), tr("the mesh (screenshot takes a picture)")}});
    }
    QString group = args.value(QLatin1String("plot")).toString();
    // A process flow's step: its state plotted - a colour map (its net
    // doping by default) or, with 'sims', its profile down x on a log axis,
    // a measured one with it.
    if (const QString stepArg = args.value(QLatin1String("step")).toString().trimmed(); !stepArg.isEmpty() && group.isEmpty()) {
        QString why;
        const QString tag = processStepTag(doc->model(), stepArg, &why);
        if (tag.isEmpty()) return errorResult(why);
        std::optional<double> at;
        if (args.contains(QLatin1String("x"))) at = args.value(QLatin1String("x")).toDouble();
        const std::shared_ptr<SolutionSet> set = doc->processSolutions(tag, at, &why);
        if (!set) return errorResult(why);
        MultiphysicsDoc::ProcessPlot plot;
        plot.profile = args.value(QLatin1String("sims")).toBool();
        plot.expression = args.value(QLatin1String("expression")).toString();
        plot.title = args.value(QLatin1String("title")).toString();
        plot.unit = args.value(QLatin1String("unit")).toString();
        plot.colors = args.value(QLatin1String("colors")).toString();
        plot.x = at;
        if (args.contains(QLatin1String("depth"))) plot.depth = args.value(QLatin1String("depth")).toDouble();
        for (const QString& sp : args.value(QLatin1String("species")).toString().split(QLatin1Char(','), Qt::SkipEmptyParts)) plot.species << sp.trimmed();
        plot.active = args.value(QLatin1String("active")).toBool();
        const QString made = doc->makeProcessPlot(tag, plot, &why);
        if (made.isEmpty()) return errorResult(why);
        if (plot.profile) {
            QStringList removed;
            const QString display = doc->showGraphs(made, &why, true, &removed);
            if (display.isEmpty()) return errorResult(why);
            const FNode* g = doc->model().find(made);
            QJsonArray shown;
            for (const FNode& lg : g->children) shown.append(lg.text(QStringLiteral("expression")));
            QJsonObject o{{QStringLiteral("plot group"), made},
                          {QStringLiteral("display"), QDir::toNativeSeparators(display)},
                          {QStringLiteral("dataset"), QDir::toNativeSeparators(display.left(display.size() - 4) + QStringLiteral(".dat"))},
                          {QStringLiteral("graphs"), shown}};
            // A measured profile with it: imported beside the display, each
            // of its columns a trace on its diagram.
            if (const QString measured = args.value(QLatin1String("measured")).toString().trimmed(); !measured.isEmpty()) {
                const QJsonObject imported = importData(QJsonObject{{QStringLiteral("file"), measured}, {QStringLiteral("path"), display}});
                if (imported.value(QLatin1String("isError")).toBool()) return imported;
                const QJsonObject info =
                    QJsonDocument::fromJson(imported.value(QLatin1String("content")).toArray().at(0).toObject().value(QLatin1String("text")).toString().toUtf8()).object();
                QJsonArray traces;
                for (const QJsonValue& t : info.value(QLatin1String("traces")).toArray()) {
                    const QJsonObject r = addTrace(QJsonObject{{QStringLiteral("path"), display}, {QStringLiteral("variable"), t.toString()}, {QStringLiteral("style"), QStringLiteral("circles")}});
                    if (!r.value(QLatin1String("isError")).toBool()) traces.append(t);
                }
                o.insert(QStringLiteral("measured"), QJsonObject{{QStringLiteral("dataset"), info.value(QLatin1String("name"))}, {QStringLiteral("traces"), traces}});
            }
            o.insert(QStringLiteral("see it"), tr("the data display is in front: screenshot takes a picture; get_dataset reads it"));
            return jsonResult(o);
        }
        group = made;
    }
    // A plot group of the same plots there already: shown, not made again -
    // its time, point, frequency or mode those the call gives.
    bool reused = false;
    QStringList setByTheCall;
    for (const char* key : {"time", "point", "frequency", "mode"})
        if (args.contains(QLatin1String(key))) setByTheCall << QString::fromLatin1(key);
    if (group.isEmpty()) {
        // A plot group of the expression: added (one step of Undo).
        const QString expression = args.value(QLatin1String("expression")).toString();
        if (expression.isEmpty()) {
            QStringList groups;
            for (const FNode& g : doc->model().results().children)
                if (g.type == QLatin1String("plotgroup") || g.type == QLatin1String("plotgroup1d")) groups << QStringLiteral("%1 (%2)").arg(g.name(), g.tag);
            return errorResult(tr("Which plot? 'plot' (a plot group: %1), 'expression' (one made), or 'show' geometry or mesh.")
                                   .arg(groups.isEmpty() ? tr("none yet") : groups.join(QStringLiteral(", "))));
        }
        Model m = doc->model();
        // A global over a solution's outputs - a spectrum's qw.alphaTE, a
        // current in time -: graphed against them. (A surface of it was one
        // colour at the last energy.)
        if (const std::shared_ptr<Solution> sol = doc->solution(args.value(QLatin1String("study")).toString()); sol && sol->snapshotCount() > 1) {
            Dim dim;
            QString why;
            if (!sol->globalSeries(expression, &dim, &why).empty()) {
                FNode g = m.make(QStringLiteral("plotgroup1d"));
                g.label = args.value(QLatin1String("title")).toString(expression);
                if (args.contains(QLatin1String("study"))) g.props.insert(QStringLiteral("study"), args.value(QLatin1String("study")).toString());
                FNode gg = m.make(QStringLiteral("globalgraph"));
                gg.tag += QStringLiteral("_") + g.tag;
                gg.props.insert(QStringLiteral("expression"), expression);
                if (args.contains(QLatin1String("unit"))) gg.props.insert(QStringLiteral("unit"), args.value(QLatin1String("unit")).toString());
                g.children.push_back(gg);
                if (const QString again = samePlotGroup(doc->model(), g, setByTheCall); !again.isEmpty()) {
                    group = again;
                    reused = true;
                } else {
                    FNode* added = m.add(m.results().tag, g);
                    if (!added) return errorResult(tr("The plot group could not be added."));
                    group = added->tag;
                    doc->setModel(m, tr("Add %1").arg(g.label));
                }
            }
        }
    }
    if (group.isEmpty()) {
        const QString expression = args.value(QLatin1String("expression")).toString();
        Model m = doc->model();
        FNode g = m.make(QStringLiteral("plotgroup"));
        g.label = args.value(QLatin1String("title")).toString(expression);
        if (args.contains(QLatin1String("study"))) g.props.insert(QStringLiteral("study"), args.value(QLatin1String("study")).toString());
        FNode s = m.make(QStringLiteral("surface"));
        s.tag += QStringLiteral("_") + g.tag;
        s.props.insert(QStringLiteral("expression"), expression);
        if (args.contains(QLatin1String("unit"))) s.props.insert(QStringLiteral("unit"), args.value(QLatin1String("unit")).toString());
        if (args.contains(QLatin1String("colors"))) s.props.insert(QStringLiteral("colors"), args.value(QLatin1String("colors")).toString());
        g.children.push_back(s);
        if (args.value(QLatin1String("contours")).toBool()) {
            FNode c = m.make(QStringLiteral("contour"));
            c.tag += QStringLiteral("_") + g.tag;
            c.props.insert(QStringLiteral("expression"), expression);
            if (args.contains(QLatin1String("unit"))) c.props.insert(QStringLiteral("unit"), args.value(QLatin1String("unit")).toString());
            g.children.push_back(c);
        }
        if (const QString again = samePlotGroup(doc->model(), g, setByTheCall); !again.isEmpty()) {
            group = again;
            reused = true;
        } else {
            FNode* added = m.add(m.results().tag, g);
            if (!added) return errorResult(tr("The plot group could not be added."));
            group = added->tag;
            doc->setModel(m, tr("Add %1").arg(g.label));
        }
    }
    // At a time, a sweep's point: the plot group's settings (one step of Undo).
    if (args.contains(QLatin1String("time")) || args.contains(QLatin1String("point")) || args.contains(QLatin1String("frequency"))
        || args.contains(QLatin1String("mode"))) {
        const QString time = args.value(QLatin1String("time")).toVariant().toString();
        const QString frequency = args.value(QLatin1String("frequency")).toVariant().toString();
        const int point = args.value(QLatin1String("point")).toInt(0);
        const bool hasTime = args.contains(QLatin1String("time")), hasPoint = args.contains(QLatin1String("point"));
        const bool hasFrequency = args.contains(QLatin1String("frequency")), hasMode = args.contains(QLatin1String("mode"));
        const int mode = args.value(QLatin1String("mode")).toInt(1);
        if (hasMode) {
            const FNode* g = doc->model().find(group);
            const QString study = g ? g->text(QStringLiteral("study")) : QString();
            if (const std::shared_ptr<SolutionSet> set = doc->solutions(study))
                if (const QString bad = modeAsked(*set, mode); !bad.isEmpty()) return errorResult(bad);
        }
        QString why;
        if (!doc->editNode(group, [&](FNode& n) {
                if (hasTime) n.props.insert(QStringLiteral("time"), time);
                if (hasFrequency) n.props.insert(QStringLiteral("frequency"), frequency);
                if (hasMode) n.props.insert(QStringLiteral("mode"), mode);
                if (hasPoint) n.props.insert(QStringLiteral("point"), point);
            }, tr("Show a Solution"), &why))
            return errorResult(why);
    }
    QString why;
    if (const FNode* g = doc->model().find(group); g && g->type == QLatin1String("plotgroup1d")) {
        // Graphs: a dataset and its data display.
        QStringList removed, kept;
        const QString display = doc->showGraphs(group, &why, true, &removed, &kept);
        if (display.isEmpty()) return errorResult(why);
        QJsonObject o{{QStringLiteral("plot group"), group},
                      {QStringLiteral("display"), QDir::toNativeSeparators(display)},
                      {QStringLiteral("dataset"), QDir::toNativeSeparators(display.left(display.size() - 4) + QStringLiteral(".dat"))},
                      {QStringLiteral("see it"), tr("the data display is in front: screenshot takes a picture; get_dataset reads it")}};
        if (reused) o.insert(QStringLiteral("reused"), tr("%1 has these plots already: shown, not made again").arg(group));
        // (Its display's diagrams of an older group of this tag: gone, said.)
        if (!removed.isEmpty()) o.insert(QStringLiteral("removed from its display"), QJsonArray::fromStringList(removed));
        // The diagram was there: what of it is the user's and was left
        // alone. Its ranges, colours and paintings stay
        // in any case - the diagram is shown again, not made anew.
        if (!kept.isEmpty())
            o.insert(QStringLiteral("kept as the user set it"), QJsonArray::fromStringList(kept));
        return jsonResult(o);
    }
    if (!doc->showPlotGroup(group, &why)) return errorResult(why);
    const std::shared_ptr<const PlotScene> scene = doc->plotScene();
    QJsonObject o{{QStringLiteral("shown"), scene->title}, {QStringLiteral("plot group"), group}};
    if (reused) o.insert(QStringLiteral("reused"), tr("%1 has these plots already: shown, not made again").arg(group));
    if (!doc->shownInstance().isEmpty()) o.insert(QStringLiteral("solution"), doc->shownInstance());
    if (scene->surface) {
        const QString unit = scene->values.unit.name.isEmpty() ? dimName(scene->values.dim) : scene->values.unit.name;
        o.insert(QStringLiteral("range"), QStringLiteral("%1 to %2 %3").arg(formatNumber(scene->values.min, 5), formatNumber(scene->values.max, 5), unit));
    }
    if (!scene->problems.isEmpty()) o.insert(QStringLiteral("problems"), QJsonArray::fromStringList(scene->problems));
    o.insert(QStringLiteral("see it"), tr("screenshot takes a picture of the window"));
    return jsonResult(o);
}

QJsonObject QucsControl::femExport(const QJsonObject& args)
{
    QString error;
    // (A 3D model's: Multiphysics 3D's.)
    if (Multiphysics3DDoc* three = fem3DocumentFor(args, &error)) return fem3Export(three, args);
    if (!error.isEmpty()) return errorResult(error);
    MultiphysicsDoc* doc = femDocument(args, &error);
    if (doc == nullptr) return errorResult(error);
    const QString tag = args.value(QLatin1String("export")).toString().trimmed();
    const FNode* exports = doc->model().results().child(QStringLiteral("exports"));
    if (tag.isEmpty()) {
        QStringList list;
        if (exports)
            for (const FNode& e : exports->children) list << QStringLiteral("%1 (%2)").arg(e.name(), e.tag);
        return errorResult(tr("Which export? 'export': %1 - fem_edit adds one under \"exports\" (touchstone, spice, qucspart, fieldexport, modeprofile, lumericalmode, lumericalcharge, lumericalmqw).")
                               .arg(list.isEmpty() ? tr("none yet") : list.join(QStringLiteral(", "))));
    }
    if (args.value(QLatin1String("copy")).toBool()) {
        QString why;
        if (!doc->copyPart(tag, &why)) return errorResult(why);
        return jsonResult(QJsonObject{{QStringLiteral("copied"), tr("the RLCG part is on the clipboard: paste it into a schematic")}});
    }
    QString why;
    const QString path = doc->runExport(tag, &why, [this](const QString& file) { return unaskedWrite(file); });
    if (path.isEmpty()) return errorResult(why);
    QFile f(path);
    QString head;
    if (f.open(QIODevice::ReadOnly)) {
        const QByteArray bytes = f.read(1500);
        // (NumPy's: its header, the array's shape - not its numbers' bytes.)
        if (bytes.startsWith("\x93NUMPY") && bytes.size() > 10) {
            const int length = quint8(bytes[8]) | (quint8(bytes[9]) << 8);
            head = QString::fromLatin1(bytes.mid(10, length)).trimmed();
        } else if (bytes.startsWith("MATLAB 5.0 MAT-file") || bytes.startsWith("PK\x03\x04")) {
            // (A .mat or .npz: what it holds, as its export said it - not its bytes.)
            const QStringList said = doc->messages();
            head = said.isEmpty() ? QString() : said.last().section(QStringLiteral(" written - "), 1);
        } else {
            head = QString::fromUtf8(bytes);
        }
    }
    return jsonResult(QJsonObject{{QStringLiteral("written"), QDir::toNativeSeparators(path)}, {QStringLiteral("begins"), head}});
}

// ------------------------------------------------------------- 3D models
//
// A 3D model (.qfem3d, Multiphysics 3D's) by the same tools: its tree, its
// geometry's domains, faces and edges, its mesh, its studies in time and
// over a sweep, values at points (x, y, z), over domains, faces or edges and
// along a line, its 3D plot groups and its exports.

Multiphysics3DDoc* QucsControl::fem3DocumentFor(const QJsonObject& args, QString* error)
{
    const QString given = args.value(QLatin1String("path")).toString().trimmed();
    if (!given.isEmpty()) {
        QString none;
        QucsDoc* doc = document(QJsonObject{{QStringLiteral("path"), given}}, &none);
        if (doc == nullptr) {
            const QString file = absolute(given);
            if (!QFileInfo(file).isFile() || !QucsApp::isMultiphysics3DFile(file)) return nullptr;
            misc::ErrorCapture said;
            if (!a_app->gotoPage(file)) {
                if (error) *error = tr("%1 could not be opened: %2").arg(QDir::toNativeSeparators(file), said.errors().join(QLatin1Char(' ')));
                return nullptr;
            }
            doc = document(QJsonObject{{QStringLiteral("path"), file}}, &none);
        }
        return dynamic_cast<Multiphysics3DDoc*>(doc);
    }
    if (a_app->DocumentTab->count() > 0) return qobject_cast<Multiphysics3DDoc*>(a_app->DocumentTab->currentWidget());
    return nullptr;
}

namespace {

QJsonArray triple(const Vec3& v)
{
    return QJsonArray{formatNumber(v.x, 6), formatNumber(v.y, 6), formatNumber(v.z, 6)};
}

QJsonArray boxOf(const Box3& b)
{
    return QJsonArray{formatNumber(b.x0, 6), formatNumber(b.y0, 6), formatNumber(b.z0, 6), formatNumber(b.x1, 6), formatNumber(b.y1, 6), formatNumber(b.z1, 6)};
}

/// A 3D geometry for a tool: its counts, unit and objects, and its domains,
/// faces and edges - each by its number from 1 - to \a most of each.
QJsonObject topology3Json(const Topology3& t, int most)
{
    QJsonObject o{{QStringLiteral("domains"), int(t.domains.size())},
                  {QStringLiteral("faces"), int(t.faces.size())},
                  {QStringLiteral("edges"), int(t.edges.size())},
                  {QStringLiteral("points"), int(t.points.size())},
                  {QStringLiteral("unit"), t.unitName},
                  {QStringLiteral("bounds"), boxOf(t.bounds)},
                  {QStringLiteral("objects"), QJsonArray::fromStringList(t.objectNames)}};
    auto names = [&t](const QSet<int>& objects) {
        QStringList out;
        for (int oi : objects) out << t.objectNames.value(oi);
        out.sort();
        return QJsonArray::fromStringList(out);
    };
    QJsonArray domains;
    for (int d = 0; d < int(t.domains.size()) && d < most; ++d) {
        const Topology3::Domain& dm = t.domains[std::size_t(d)];
        domains.append(QJsonObject{{QStringLiteral("number"), d + 1},
                                   {QStringLiteral("object"), t.objectNames.value(dm.owner)},
                                   {QStringLiteral("in objects"), names(dm.objects)},
                                   {QStringLiteral("volume"), formatNumber(dm.volume, 6)},
                                   {QStringLiteral("bounds"), boxOf(dm.bounds)},
                                   {QStringLiteral("a point in it"), triple(dm.inside)}});
    }
    o.insert(QStringLiteral("domain list"), domains);
    QJsonArray faces;
    for (int f = 0; f < int(t.faces.size()) && f < most; ++f) {
        const Topology3::Face& fc = t.faces[std::size_t(f)];
        QJsonArray between;
        if (fc.back >= 0) between.append(fc.back + 1);
        if (fc.front >= 0) between.append(fc.front + 1);
        QJsonObject fo{{QStringLiteral("number"), f + 1},
                       {QStringLiteral("between domains"), between},
                       {QStringLiteral("of objects"), names(fc.objects)},
                       {QStringLiteral("area"), formatNumber(fc.area, 6)},
                       {QStringLiteral("kind"), fc.floor ? QStringLiteral("floor") : QStringLiteral("wall")},
                       {QStringLiteral("bounds"), boxOf(fc.bounds)}};
        if (fc.planar) fo.insert(QStringLiteral("normal"), triple(fc.normal));
        faces.append(fo);
    }
    o.insert(QStringLiteral("face list"), faces);
    QJsonArray edges;
    for (int e = 0; e < int(t.edges.size()) && e < most; ++e) {
        const Topology3::Edge& ed = t.edges[std::size_t(e)];
        QJsonArray of;
        for (int f : ed.faces) of.append(f + 1);
        edges.append(QJsonObject{{QStringLiteral("number"), e + 1},
                                 {QStringLiteral("of faces"), of},
                                 {QStringLiteral("length"), formatNumber(ed.length, 6)},
                                 {QStringLiteral("middle"), triple(ed.middle)}});
    }
    o.insert(QStringLiteral("edge list"), edges);
    if (int(std::max({t.domains.size(), t.faces.size(), t.edges.size()})) > most)
        o.insert(QStringLiteral("more"), QStringLiteral("only the first %1 of each are listed ('max' lists more)").arg(most));
    return o;
}

/// A 3D model's geometry as a tool says it: its counts, being built, or
/// where it stopped.
QString geometry3Said(Multiphysics3DDoc* doc)
{
    if (doc->geometryStale() || doc->geometryBeingBuilt()) return QucsControl::tr("being built (fem_build waits for it)");
    const GeometryBuild3& g = doc->geometry();
    if (!g.ok()) {
        const FNode* n = doc->model().find(g.failedAt);
        return QucsControl::tr("stopped at %1: %2").arg(n ? n->name() : g.failedAt, g.errors.value(g.failedAt));
    }
    if (!g.topology || g.topology->domains.empty()) return QucsControl::tr("no solids yet");
    return QucsControl::tr("%1 domains, %2 faces, %3 edges, %4 points")
        .arg(g.topology->domains.size())
        .arg(g.topology->faces.size())
        .arg(g.topology->edges.size())
        .arg(g.topology->points.size());
}

/// A 3D solve's estimates into \a o: each physics' unknowns, nonzeros, and
/// memory and time by each solver, the limit and whether it is past it.
void estimatesInto(QJsonObject& o, const std::vector<Estimate3>& estimates)
{
    if (estimates.empty()) return;
    const auto secondsOf = [](double s) { return QStringLiteral("%1 s").arg(formatNumber(s, 2)); };
    QJsonArray list;
    for (const Estimate3& e : estimates)
        list.append(QJsonObject{{QStringLiteral("physics"), e.physics},
                                {QStringLiteral("order"), e.order},
                                {QStringLiteral("unknowns"), double(e.unknowns)},
                                {QStringLiteral("nonzeros"), double(e.nonzeros)},
                                {QStringLiteral("iterative"), QJsonObject{{QStringLiteral("memory"), bytesText(e.iterativeBytes)},
                                                                          {QStringLiteral("time"), secondsOf(e.iterativeSeconds)}}},
                                {QStringLiteral("direct"), QJsonObject{{QStringLiteral("memory"), bytesText(e.directBytes)},
                                                                       {QStringLiteral("time"), secondsOf(e.directSeconds)}}},
                                {QStringLiteral("solved by"), e.method == QLatin1String("auto") ? QStringLiteral("auto (multigrid, or a Cholesky for many right-hand sides)")
                                                                                                  : e.method}});
    o.insert(QStringLiteral("estimates"), list);
    const double limit = Multiphysics3DDoc::memoryLimit();
    o.insert(QStringLiteral("memory limit"), limit > 0 ? QucsControl::tr("%1 (Multiphysics 3D > Settings)").arg(bytesText(limit)) : QucsControl::tr("none"));
    if (const QString past = pastTheLimit(estimates, limit); !past.isEmpty()) o.insert(QStringLiteral("past the limit"), past);
}

/// What a 3D model's messages said since \a before: a tool's log of its call.
QJsonArray saidSince(const QStringList& messages, qsizetype before)
{
    QJsonArray out;
    for (qsizetype i = std::clamp<qsizetype>(before, 0, messages.size()); i < messages.size(); ++i) out.append(messages.at(i));
    return out;
}

} // namespace

QJsonObject QucsControl::fem3Describe(Multiphysics3DDoc* doc, const QJsonObject& args)
{
    const QString what = args.value(QLatin1String("what")).toString(QStringLiteral("model"));
    const Model& m = doc->model();
    if (what == QLatin1String("geometry")) {
        const GeometryBuild3& g = doc->geometry();
        if (doc->geometryStale() || !g.topology)
            return errorResult(tr("%1's geometry is not current (%2): fem_build builds it and waits.").arg(titleOf(doc), geometry3Said(doc)));
        if (!g.ok()) return errorResult(tr("%1's geometry %2").arg(titleOf(doc), geometry3Said(doc)));
        const int most = std::clamp(args.value(QLatin1String("max")).toInt(100), 1, 5000);
        QJsonObject o = topology3Json(*g.topology, most);
        if (args.contains(QLatin1String("selection"))) {
            const Level level = levelOf(args.value(QLatin1String("level")).toString(QStringLiteral("domain")));
            QString why;
            const QVector<int> picked = resolveSelection3(*g.topology, m, level, args.value(QLatin1String("selection")).toObject(), &why);
            if (!why.isEmpty()) return errorResult(why);
            o.insert(QStringLiteral("selection picks"), QJsonObject{{QStringLiteral("level"), levelName(level)}, {QStringLiteral("numbers"), numbers(picked)}});
        }
        return jsonResult(o);
    }
    if (what == QLatin1String("variables")) {
        QJsonArray vars;
        for (const Variable& v : modelVariables3(m))
            vars.append(QJsonObject{{QStringLiteral("name"), v.name}, {QStringLiteral("unit"), dimName(v.dim)}, {QStringLiteral("description"), v.description}});
        QJsonObject o{{QStringLiteral("variables"), vars}};
        const QString study = args.value(QLatin1String("study")).toString();
        if (const auto s = doc->solution(); s && !study.isEmpty() && study != s->studyTag) {
            o.insert(QStringLiteral("globals"), tr("none of %1: the study solved is %2").arg(study, s->studyTag));
        } else if (const auto s = doc->solution()) {
            QJsonArray globals;
            for (const Variable& g : s->globals())
                globals.append(QJsonObject{{QStringLiteral("name"), g.name}, {QStringLiteral("value"), s->globalText(g.name)}, {QStringLiteral("description"), g.description}});
            o.insert(QStringLiteral("globals"), globals);
        } else {
            o.insert(QStringLiteral("globals"), tr("none until the study is solved (fem_solve)"));
        }
        return jsonResult(o);
    }
    if (what != QLatin1String("model")) return errorResult(tr("'what' is model, geometry, variables, format or material."));
    const int depth = std::clamp(args.value(QLatin1String("depth")).toInt(8), 1, 16);
    QJsonObject o{{QStringLiteral("model"), titleOf(doc)},
                  {QStringLiteral("file"), doc->getDocName().isEmpty() ? tr("(not saved yet)") : QDir::toNativeSeparators(doc->getDocName())},
                  {QStringLiteral("space"), QStringLiteral("3D")},
                  {QStringLiteral("tree"), nodeJson(m.root, depth)}};
    const std::shared_ptr<ParameterScope> ps = doc->parameters();
    QJsonArray parameters;
    for (const Model::Parameter& p : m.parameters()) {
        QJsonObject po{{QStringLiteral("name"), p.name}, {QStringLiteral("expression"), p.expression}};
        if (ps->errors.contains(p.name)) po.insert(QStringLiteral("error"), ps->errors.value(p.name));
        else po.insert(QStringLiteral("value"), formatQuantity(ps->values.value(p.name), ps->dims.value(p.name)));
        parameters.append(po);
    }
    o.insert(QStringLiteral("parameters"), parameters);
    o.insert(QStringLiteral("geometry"), geometry3Said(doc));
    if (const auto mesh = doc->mesh(); mesh && !doc->meshStale())
        o.insert(QStringLiteral("mesh"), tr("%1 prisms, %2 nodes, %3 layers").arg(mesh->prisms.size()).arg(mesh->nodes.size()).arg(mesh->heights.size() > 1 ? mesh->heights.size() - 1 : 0));
    else
        o.insert(QStringLiteral("mesh"), tr("not made yet, or of the model before its last change (fem_build what=mesh makes it)"));
    if (const auto s = doc->solution()) {
        QJsonObject so{{QStringLiteral("study"), s->studyTag}, {QStringLiteral("seconds"), s->seconds}};
        if (doc->solutionStale()) so.insert(QStringLiteral("stale"), tr("of the model before its last change: fem_solve again"));
        // (Its log, as fem_solve answered it - kept with the solution: what
        // a solve in the background said, read back after.)
        QJsonArray log;
        const QStringList& lines = s->log;
        const qsizetype from = std::max<qsizetype>(0, lines.size() - 60);
        if (from > 0) log.append(tr("(%1 lines before these)").arg(from));
        for (qsizetype i = from; i < lines.size(); ++i) log.append(lines.at(i));
        if (!log.isEmpty()) so.insert(QStringLiteral("log"), log);
        if (s->timeDependent) so.insert(QStringLiteral("output times"), int(s->outputTimes().size()));
        if (doc->solutions().size() > 1) so.insert(QStringLiteral("sweep points"), int(doc->solutions().size()));
        o.insert(QStringLiteral("solved"), so);
    } else {
        o.insert(QStringLiteral("solved"), tr("not yet (fem_solve)"));
    }
    if (!doc->idle()) o.insert(QStringLiteral("at work"), doc->jobProgress().isEmpty() ? tr("a build is waiting to start") : doc->jobProgress());
    return jsonResult(o);
}

QJsonObject QucsControl::fem3Model(const QJsonObject& args, Multiphysics3DDoc* doc)
{
    const QString action = args.value(QLatin1String("action")).toString();
    const QString given = args.value(QLatin1String("path")).toString().trimmed();
    // A whole model given: read as a 3D one, its keys and properties checked.
    auto modelOf = [&args](QString* why) -> std::optional<Model> {
        const QJsonObject mo = args.value(QLatin1String("model")).toObject();
        if (const QStringList unknown = unknownModelKeysOf(mo); !unknown.isEmpty()) {
            *why = tr("'model': %1 (fem_describe what=format space=3D gives a model's form).").arg(unknown.join(QStringLiteral("; ")));
            return std::nullopt;
        }
        std::optional<Model> m = Model::fromJson(QJsonDocument(mo).toJson(), why);
        if (!m) {
            *why = tr("'model': %1").arg(*why);
            return std::nullopt;
        }
        if (const QStringList unknown = unknownPropertiesOf(m->root); !unknown.isEmpty()) {
            *why = tr("'model': %1 (fem_describe what=format lists what each kind of node takes).").arg(unknown.join(QStringLiteral("; ")));
            return std::nullopt;
        }
        if (!m->is3D()) {
            *why = tr("'model' is a 2D one: the Multiphysics tab's, a .qfem (its format 'qucs-s multiphysics 3d 1' for a 3D one).");
            return std::nullopt;
        }
        return m;
    };
    auto withSuffix = [](QString file) {
        if (!file.endsWith(QLatin1String(".qfem3d"), Qt::CaseInsensitive)) file += QStringLiteral(".qfem3d");
        return file;
    };
    if (action == QLatin1String("new")) {
        std::optional<Model> m = Model::blank3d();
        if (args.contains(QLatin1String("model"))) {
            QString why;
            m = modelOf(&why);
            if (!m) return errorResult(why + tr(" Nothing was made."));
        }
        QString file;
        if (!given.isEmpty()) {
            file = withSuffix(absolute(given));
            if (QFileInfo::exists(file) && !args.value(QLatin1String("replace")).toBool())
                return errorResult(tr("%1 is there already ('replace' writes over it).").arg(QDir::toNativeSeparators(file)));
            if (const QString no = unaskedWrite(file); !no.isEmpty()) return errorResult(no);
            for (QucsDoc* other : a_app->allDocuments())
                if (!other->getDocName().isEmpty() && sameFile(other->getDocName(), file))
                    return errorResult(tr("%1 is open: close it first.").arg(QDir::toNativeSeparators(file)));
            if (const QString folder = QFileInfo(file).absolutePath(); !QFileInfo(folder).isDir() && !QDir().mkpath(folder))
                return errorResult(tr("The folder %1 cannot be made: the model is not written.").arg(QDir::toNativeSeparators(folder)));
        }
        Multiphysics3DDoc* made = a_app->newMultiphysics3DModel();
        if (made == nullptr) return errorResult(tr("No 3D model could be made."));
        made->setModel(*m, tr("Model"));
        // (A blank one has nothing to lose.)
        if (args.contains(QLatin1String("model"))) nothingToUndoYetUnsaved(made->undoStack());
        else made->undoStack()->clear();
        if (!file.isEmpty()) {
            made->setName(file);
            if (made->save() != 0) return errorResult(tr("%1 cannot be written.").arg(QDir::toNativeSeparators(file)));
            a_app->titleDocumentTab(made);
        }
        if (made->geometryStale()) made->requestGeometry();
        QJsonObject out{{QStringLiteral("file"), made->getDocName().isEmpty() ? tr("(not saved yet)") : QDir::toNativeSeparators(made->getDocName())},
                        {QStringLiteral("title"), titleOf(made)},
                        {QStringLiteral("space"), QStringLiteral("3D")},
                        {QStringLiteral("geometry"), geometry3Said(made)}};
        // (A sweep's rows checked as written: a length without its unit.)
        if (const QStringList sweeps = sweepProblems(*m); !sweeps.isEmpty()) out.insert(QStringLiteral("check"), QJsonArray::fromStringList(sweeps));
        return jsonResult(out);
    }
    if (action == QLatin1String("open")) {
        const QString file = absolute(given);
        if (!QFileInfo(file).isFile()) return errorResult(tr("There is no model %1.").arg(QDir::toNativeSeparators(file)));
        QString error;
        Multiphysics3DDoc* opened = fem3DocumentFor(QJsonObject{{QStringLiteral("path"), file}}, &error);
        if (opened == nullptr) return errorResult(error.isEmpty() ? tr("%1 is not a 3D multiphysics model.").arg(QFileInfo(file).fileName()) : error);
        QJsonObject o{{QStringLiteral("opened"), QDir::toNativeSeparators(file)},
                      {QStringLiteral("title"), titleOf(opened)},
                      {QStringLiteral("space"), QStringLiteral("3D")},
                      {QStringLiteral("geometry"), geometry3Said(opened)}};
        if (!opened->readNotes().isEmpty()) o.insert(QStringLiteral("read"), opened->readNotes());
        return jsonResult(o);
    }
    if (doc == nullptr) return errorResult(tr("There is no 3D model to %1.").arg(action));
    if (action == QLatin1String("save")) {
        const QString was = titleOf(doc);
        QString file = doc->getDocName();
        QString as = args.value(QLatin1String("as")).toString().trimmed();
        if (as.isEmpty() && !given.isEmpty() && doc->getDocName().isEmpty()) {
            QString none;
            if (!document(QJsonObject{{QStringLiteral("path"), given}}, &none)) as = given;
        }
        if (!as.isEmpty()) {
            file = withSuffix(absolute(as));
            const bool own = !doc->getDocName().isEmpty() && sameFile(doc->getDocName(), file);
            if (!own && QFileInfo::exists(file) && !args.value(QLatin1String("replace")).toBool())
                return errorResult(tr("%1 is there already ('replace' writes over it).").arg(QDir::toNativeSeparators(file)));
            for (QucsDoc* other : a_app->allDocuments())
                if (other != doc && !other->getDocName().isEmpty() && sameFile(other->getDocName(), file))
                    return errorResult(tr("%1 is open: another document's file.").arg(QDir::toNativeSeparators(file)));
        }
        if (file.isEmpty()) return errorResult(tr("%1 has no file yet: give 'as'.").arg(was));
        if (const QString no = unaskedWrite(file); !no.isEmpty()) return errorResult(no);
        doc->setName(file);
        if (doc->save() != 0) return errorResult(tr("%1 cannot be written.").arg(QDir::toNativeSeparators(file)));
        a_app->titleDocumentTab(doc);
        return jsonResult(QJsonObject{{QStringLiteral("saved"), QDir::toNativeSeparators(file)}, {QStringLiteral("model"), was}});
    }
    if (action == QLatin1String("set")) {
        QString why;
        const std::optional<Model> m = modelOf(&why);
        if (!m) return errorResult(why + tr(" The model is unchanged."));
        doc->setModel(*m, tr("Model"));
        if (doc->geometryStale()) doc->requestGeometry();
        return jsonResult(QJsonObject{{QStringLiteral("set"), tr("the whole model, one step of Undo")}, {QStringLiteral("geometry"), geometry3Said(doc)}});
    }
    return errorResult(tr("A 3D model is made (new), opened, saved or set; 'import' and 'materials' are the 2D models'."));
}

void QucsControl::fem3Build(Multiphysics3DDoc* doc, const QJsonObject& args, const Done& given)
{
    if (args.contains(QLatin1String("until")))
        return given(errorResult(tr("'until' builds a 2D model's geometry up to a feature or a process flow's step; a 3D model's is built whole.")));
    const int timeout = waitsFor(QStringLiteral("fem_build"), args);
    const bool mesh = args.value(QLatin1String("what")).toString(QStringLiteral("geometry")) == QLatin1String("mesh");
    const int most = std::clamp(args.value(QLatin1String("max")).toInt(100), 1, 5000);
    QPointer<Multiphysics3DDoc> d(doc);
    // (As femBuild(): cancelled, what it began stopped, and no other's.)
    auto begun = std::make_shared<int>(0);
    const auto work = std::make_shared<quint64>(0);
    const Done done = answersFor(given, begun, [d, work] { return d && d->stopWork(*work); },
                                 tr("Cancelled by the client: the work it waited for, which it had not begun, goes on."));
    const QDeadlineTimer deadline(qint64(timeout) * 1000);
    if (doc->solving() || doc->meshing()) {
        // (Waited for first, not asked for beside it: a stop of the one would
        //  be a stop of both.)
        const quint64 stops = doc->stops();
        doc->whenJobEnds(timeout * 1000, [this, call = running(), d, done, begun, work, mesh, most, deadline, timeout, stops](bool ended) {
            if (*begun == -1) return;
            if (!d) return done(errorResult(tr("The model was closed.")));
            if (!ended) return done(errorResult(stillBusyBefore(timeout)));
            if (d->stops() != stops) return done(errorResult(stoppedBefore()));
            fem3BuildNow(d, call, done, begun, work, mesh, most, deadline, timeout);
        });
        return;
    }
    fem3BuildNow(doc, running(), done, begun, work, mesh, most, deadline, timeout);
}

void QucsControl::fem3BuildNow(Multiphysics3DDoc* doc, const Running& call, const Done& done, const std::shared_ptr<int>& begun,
                               const std::shared_ptr<quint64>& work, bool mesh, int most, const QDeadlineTimer& deadline, int timeout)
{
    QPointer<Multiphysics3DDoc> d(doc);
    const qsizetype before = doc->messages().size();
    *begun = 1;
    runBegins(call, doc);
    if (mesh) *work = doc->buildMesh();
    else if (doc->geometryStale()) *work = doc->requestGeometry();
    runIs(call, doc, *work);
    doc->whenWorkEnds(*work, int(std::max<qint64>(1, deadline.remainingTime())), [d, done, begun, mesh, most, timeout, before](bool ended) {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        if (!ended)
            return done(errorResult(tr("Still building after %1 s, %2: it goes on (fem_build again waits more; fem_stop stops it).").arg(timeout).arg(d->jobProgress())));
        const GeometryBuild3& g = d->geometry();
        if (!g.ok() || !g.topology) return done(errorResult(tr("The geometry %1.").arg(geometry3Said(d))));
        // (The geometry there is, is of the model as it was.)
        if (!mesh && d->geometryStale()) return done(errorResult(tr("The geometry was not made: it was stopped, or the model changed meanwhile (fem_build again makes it).")));
        if (!mesh) {
            QJsonObject o = topology3Json(*g.topology, most);
            o.insert(QStringLiteral("shown"), tr("in the model's tab (screenshot takes a picture)"));
            return done(jsonResult(o));
        }
        const auto m = d->mesh();
        if (!m || d->meshStale()) {
            const QJsonArray said = saidSince(d->messages(), before);
            return done(errorResult(tr("The mesh was not made: %1").arg(said.isEmpty() ? tr("stopped") : said.last().toString())));
        }
        QJsonObject o{{QStringLiteral("prisms"), int(m->prisms.size())},
                      {QStringLiteral("nodes"), int(m->nodes.size())},
                      {QStringLiteral("plan triangles"), int(m->planTriangles())},
                      {QStringLiteral("layers"), m->heights.size() > 1 ? int(m->heights.size()) - 1 : 0},
                      {QStringLiteral("smallest angle"), QStringLiteral("%1°").arg(m->minAngle, 0, 'f', 1)},
                      {QStringLiteral("worst stretch"), formatNumber(m->maxStretch, 3)},
                      {QStringLiteral("shown"), tr("in the model's tab (screenshot takes a picture)")}};
        estimatesInto(o, d->estimates());
        done(jsonResult(o));
    });
}

void QucsControl::fem3Stop(Multiphysics3DDoc* doc, const QJsonObject& args, const Done& done)
{
    if (!doc->isBusy())
        return done(jsonResult(QJsonObject{{QStringLiteral("stopped"), false}, {QStringLiteral("note"), tr("Nothing is being built or solved in %1.").arg(titleOf(doc))}}));
    const qsizetype before = doc->messages().size();
    doc->cancel();
    const int timeout = waitsFor(QStringLiteral("fem_stop"), args);
    QPointer<Multiphysics3DDoc> d(doc);
    // (What it stopped alone, as femStop().)
    doc->whenJobEnds(timeout * 1000, [d, done, before, timeout](bool ended) {
        if (!d)
            return done(jsonResult(QJsonObject{{QStringLiteral("stopped"), ended},
                                               {QStringLiteral("note"), ended ? tr("The model was closed.")
                                                                              : tr("The model was closed while its work went on: it ends at its next check, "
                                                                                   "and lets its memory go then.")}}));
        if (!ended) return done(errorResult(tr("Asked to stop, still at work after %1 s: it stops at its next check (fem_stop again waits more).").arg(timeout)));
        QJsonObject o{{QStringLiteral("stopped"), true}};
        const QJsonArray said = saidSince(d->messages(), before);
        if (!said.isEmpty()) o.insert(QStringLiteral("log"), said);
        done(jsonResult(o));
    }, true);
}

void QucsControl::fem3Solve(Multiphysics3DDoc* doc, const QJsonObject& args, const Done& given)
{
    const QString solver = args.value(QLatin1String("solver")).toString();
    if (!solver.isEmpty() && solver != QLatin1String("auto") && solver != QLatin1String("direct") && solver != QLatin1String("iterative"))
        return given(errorResult(tr("'solver' is auto, direct or iterative")));
    const bool force = args.value(QLatin1String("force")).toBool();
    const QString study = args.value(QLatin1String("study")).toString();
    if (!study.isEmpty()) {
        const FNode* s = doc->model().find(study);
        if (!s || s->type != QLatin1String("study")) return given(errorResult(tr("There is no study %1.").arg(study)));
    }
    const int timeout = waitsFor(QStringLiteral("fem_solve"), args);
    QPointer<Multiphysics3DDoc> d(doc);
    auto begun = std::make_shared<int>(0);   // 1: its solve begun, -1: cancelled
    const auto work = std::make_shared<quint64>(0);   // ... by its number
    const Done done = answersFor(given, begun, [d, work] { return d && d->stopWork(*work); }, tr("Cancelled by the client before it began."));
    const auto solve = [this, call = running(), d, study, solver, force, timeout, args, done, begun, work] {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        *begun = 1;
        runBegins(call, d);
        const qsizetype before = d->messages().size();
        const quint64 stops = d->stops();
        *work = d->compute(study, solver, force);
        runIs(call, d, *work);
        d->whenWorkEnds(*work, timeout * 1000, [this, d, timeout, args, done, begun, before, stops](bool ended) {
            if (*begun == -1) return;
            if (!d) return done(errorResult(tr("The model was closed.")));
            if (!ended)
                return done(errorResult(tr("Still solving after %1 s, %2: it goes on (fem_describe says how far; fem_stop stops it).").arg(timeout).arg(d->jobProgress())));
            // (Stopped in its tab, or by another call: nothing of it is kept, and
            // the solution there is, an earlier solve's - of another study, it may
            // be -, is not its answer.)
            if (d->stops() != stops)
                return done(errorResult(tr("%1's solve was stopped before it ended: there is nothing of it to answer (fem_solve again solves it).").arg(titleOf(d))));
            // (Why not, as the tab said it - before the solution there is,
            // which may be an earlier solve's: one refused past the memory
            // limit leaves it.)
            const QJsonArray said = saidSince(d->messages(), before);
            QStringList lines;
            for (const QJsonValue& v : said)
                if (v.toString().startsWith(tr("Not solved"))) lines << v.toString();
            if (!lines.isEmpty()) return done(errorResult(lines.join(QLatin1Char('\n'))));
            QJsonObject r = fem3Solved(d, args);
            if (r.value(QLatin1String("isError")).toBool())
                for (const QJsonValue& v : said)
                    if (v.toString().contains(tr("stopped"))) return done(errorResult(v.toString()));
            done(r);
        });
    };
    if (doc->idle()) return solve();
    const quint64 stops = doc->stops();
    doc->whenJobEnds(1000, [d, done, begun, solve, stops](bool ended) {
        if (*begun == -1) return;
        if (!d) return done(errorResult(tr("The model was closed.")));
        if (!ended) return done(errorResult(tr("It is busy building or solving; fem_solve again in a while.")));
        if (d->stops() != stops)
            return done(errorResult(tr("Not solved: the work it waited behind was stopped (fem_stop, Cancel); fem_solve again to solve.")));
        solve();
    });
}

QJsonObject QucsControl::fem3Solved(Multiphysics3DDoc* doc, const QJsonObject& args)
{
    Q_UNUSED(args);
    const auto s = doc->solution();
    if (!s || doc->solutionStale()) return errorResult(tr("Not solved: %1").arg(doc->messages().isEmpty() ? tr("see the model's messages") : doc->messages().last()));
    // (Its unknowns as solved: each field's values - a vector's components,
    // a magnetic field's edges and its gauge's multiplier -, not the mesh's
    // nodes; a harmonic response's complex ones once, as its log and the
    // estimate count them, its imaginary parts kept after its real ones.)
    qint64 unknowns = 0;
    for (const Field3& f : s->fields())
        if (f.space || f.edges) unknowns += qint64(f.values.size()) / (harmonicLayout(f) ? 2 : 1);
    QJsonObject o{{QStringLiteral("model"), titleOf(doc)}, {QStringLiteral("seconds"), s->seconds}, {QStringLiteral("unknowns"), unknowns}};
    QJsonArray log;
    const QStringList& lines = s->log;
    for (qsizetype i = std::max<qsizetype>(0, lines.size() - 40); i < lines.size(); ++i) log.append(lines.at(i));
    o.insert(QStringLiteral("log"), log);
    // (An eigenmode expansion's S-parameters - five globals each - are its
    // "optics" below, not listed among the globals.)
    static const QRegularExpression sParameter(QStringLiteral("\\.S(\\d\\d|_\\d+_\\d+)(_im|dB|_abs|_arg)?$"));
    auto globalsOf = [s](const Solution3& one) {
        QJsonObject g;
        for (const Variable& v : one.globals())
            if (!s->spectral || !sParameter.match(v.name).hasMatch()) g.insert(v.name, one.globalText(v.name));
        return g;
    };
    o.insert(QStringLiteral("globals"), globalsOf(*s));
    if (s->spectral && !s->optics.empty()) {
        // Each expansion: its S-parameter ports, and at each wavelength (21
        // at most, evenly) |S|² in dB and the phase, a row a fed port mode's
        // column - what each port mode fed leaves by each.
        QJsonArray optics;
        for (const Solution3::Optics& oc : s->optics) {
            if (oc.results.empty()) continue;
            const EmeResult& first = oc.results.front();
            QJsonArray ports;
            for (int i = 0; i < int(first.portModes.size()); ++i) {
                const EmeResult::PortMode& pm = first.portModes[std::size_t(i)];
                const EmePort& port = oc.device.ports[std::size_t(pm.port)];
                QJsonObject po{{QStringLiteral("S-parameter port"), i + 1},
                               {oc.rf ? QStringLiteral("port") : QStringLiteral("optical port"), port.name},
                               {QStringLiteral("fed"), port.excite}};
                if (port.lumped) po.insert(QStringLiteral("reference impedance"), formatQuantity(port.impedance, Dim::resistance()));
                else po.insert(QStringLiteral("mode"), pm.label);
                // (An expansion's port at its axis' start or end; a full
                // wave's has no axis - its faces, as its selection picks them.)
                if (!oc.fullWave)
                    po.insert(QStringLiteral("at"), port.atEnd ? QStringLiteral("end") : QStringLiteral("start"));
                else if (const Node* physics = doc->model().find(oc.physics))
                    for (const Node& c : physics->children)
                        if ((c.type == physics->type + QStringLiteral("/port") || c.type == physics->type + QStringLiteral("/lumpedport"))
                            && c.text(QStringLiteral("name")) == port.name) {
                            po.insert(QStringLiteral("selection"), c.props.value(QStringLiteral("selection")));
                            break;
                        }
                ports.append(po);
            }
            QJsonArray rows;
            const int n = int(oc.results.size()), step = std::max(1, (n + 19) / 20);
            for (int k = 0; k < n; k += (k + step < n || k == n - 1) ? step : n - 1 - k) {
                const EmeResult& r = oc.results[std::size_t(k)];
                QJsonObject row = oc.rf ? QJsonObject{{QStringLiteral("frequency"), formatQuantity(r.frequency, Dim::of(0, 0, -1))}}
                                        : QJsonObject{{QStringLiteral("wavelength"), formatQuantity(299792458.0 / r.frequency, Dim::length())}};
                QJsonArray neff;
                bool anyMode = false;
                for (const EmeResult::PortMode& pm : r.portModes) {
                    const bool lumped = oc.device.ports[std::size_t(pm.port)].lumped;
                    anyMode = anyMode || !lumped;
                    neff.append(lumped ? QJsonValue() : QJsonValue(formatNumber(pm.neff.real(), 6)));
                }
                if (anyMode) row.insert(QStringLiteral("neff"), neff);
                QJsonObject fed;
                for (int j = 0; j < int(r.portModes.size()); ++j) {
                    if (!oc.device.ports[std::size_t(r.portModes[std::size_t(j)].port)].excite) continue;
                    QJsonArray col;
                    for (int i = 0; i < int(r.portModes.size()); ++i)
                        col.append(QStringLiteral("S%1%2 %3 dB %4°")
                                       .arg(i + 1)
                                       .arg(j + 1)
                                       .arg(formatNumber(10 * std::log10(std::max(std::norm(r.S(i, j)), 1e-300)), 5), formatNumber(std::arg(r.S(i, j)) * 180 / M_PI, 4)));
                    col.append(tr("out %1 %").arg(formatNumber(100 * r.balance[std::size_t(j)], 6)));
                    fed.insert(QString::number(j + 1), col);
                }
                row.insert(QStringLiteral("fed"), fed);
                rows.append(row);
                if (k == n - 1) break;
            }
            QJsonObject one{{QStringLiteral("physics"), oc.physics},
                            {QStringLiteral("S-parameter ports"), ports},
                            {oc.rf ? QStringLiteral("frequencies") : QStringLiteral("wavelengths"), rows}};
            if (!oc.fullWave) {
                one.insert(QStringLiteral("cells"), int(first.cells.size()));
                one.insert(QStringLiteral("distinct cuts"), first.sections);
            }
            QJsonArray warnings;
            for (const QString& w : first.warnings) warnings.append(w);
            if (!warnings.isEmpty()) one.insert(QStringLiteral("warnings"), warnings);
            if (n > 21)
                one.insert(QStringLiteral("all"), (oc.rf ? tr("%1 frequencies solved: fem_evaluate all=true expression=%2.S21dB gives any at each, a "
                                                              "Touchstone export node (fem_export) all of the S-matrix")
                                                         : tr("%1 wavelengths solved: fem_evaluate all=true expression=%2.S21dB gives any at each, a "
                                                              "Touchstone export node (fem_export) all of the S-matrix"))
                                                      .arg(n)
                                                      .arg(oc.physics));
            optics.append(one);
        }
        o.insert(QStringLiteral("optics"), optics);
    }
    estimatesInto(o, doc->estimates());
    // (Its output times alone - not the modes, a Frequency Domain step's nor
    // a step at rest's beside them -, its globals those of the snapshot it
    // ends on.)
    if (const std::vector<int> times = s->outputTimes(); s->timeDependent && !times.empty()) {
        const QString end = studyEnd3(*s);
        const QString at = end.isEmpty() ? tr("the last") : tr("the study's end: %1").arg(end);
        o.insert(QStringLiteral("output times"), QJsonObject{{QStringLiteral("count"), int(times.size())},
                                                             {QStringLiteral("first"), formatQuantity(s->snapshotTime(times.front()), Dim::of(0, 0, 1))},
                                                             {QStringLiteral("last"), formatQuantity(s->snapshotTime(times.back()), Dim::of(0, 0, 1))},
                                                             {QStringLiteral("globals at"), at}});
    }
    if (doc->solutions().size() > 1) {
        QJsonArray points;
        for (const auto& one : doc->solutions()) points.append(QJsonObject{{QStringLiteral("point"), one->label}, {QStringLiteral("globals"), globalsOf(*one)}});
        o.insert(QStringLiteral("sweep"), points);
    }
    // Every Derived Values node's values.
    QJsonArray derived;
    if (const FNode* group = doc->model().results().child(QStringLiteral("derived")))
        for (const FNode& n : group->children) {
            if (!n.enabled) continue;
            const DerivedResult r = doc->evaluate(n.tag);
            QJsonObject one{{QStringLiteral("tag"), n.tag}, {QStringLiteral("name"), n.name()}};
            QJsonArray values;
            for (const DerivedValue& v : r.values) values.append(QJsonObject{{QStringLiteral("name"), v.name}, {QStringLiteral("value"), v.text}});
            one.insert(QStringLiteral("values"), values);
            if (!r.error.isEmpty()) one.insert(QStringLiteral("error"), r.error);
            derived.append(one);
        }
    if (!derived.isEmpty()) o.insert(QStringLiteral("derived values"), derived);
    const FNode* shown = doc->show() == Multiphysics3DDoc::Show::Plot ? doc->model().find(doc->plotGroup()) : nullptr;
    o.insert(QStringLiteral("shown"), shown ? shown->name() : tr("the solution, %1 (fem_plot shows a 3D plot group)").arg(doc->plotExpression()));
    return jsonResult(o);
}

namespace {

/// The modes of 3D solution \a s's last Eigenfrequency step - those its
/// study ends on, which 'mode' picks: their first snapshot, their count in
/// \a count (-1 and 0: none).
int lastModes3(const Solution3& s, int* count)
{
    *count = 0;
    for (int i = s.snapshotCount() - 1; i >= 0; --i)
        if (const int k = s.snapshotModeNumber(i); k > 0) {
            *count = k;
            return i - k + 1;
        }
    return -1;
}

/// Whether any of 3D solution \a s's snapshots is a mode.
bool hasModes3(const Solution3& s)
{
    int count = 0;
    lastModes3(s, &count);
    return count > 0;
}

/// Whether 3D solution \a s's snapshot \a i is a frequency's (a Frequency
/// Domain step's, a small signal's, an eigenmode expansion's wavelength) -
/// not a mode, which 'mode' picks, nor a step at rest's after them, which
/// 'rest' does (its 0 Hz no frequency asked).
bool snapshotInFrequency3(const Solution3& s, int i)
{
    return !s.snapshotMode(i) && !s.snapshotAtRest(i) && (s.spectral || s.snapshotFrequencyDomain(i));
}

/// Whether any of 3D solution \a s's snapshots is a frequency's.
bool snapshotsInFrequency3(const Solution3& s)
{
    for (int i = 0; i < s.snapshotCount(); ++i)
        if (snapshotInFrequency3(s, i)) return true;
    return false;
}

/// Its frequency's snapshot nearest the frequency \a text (Hz, or with a
/// unit; over wavelengths also a wavelength, by its unit - a plain number
/// as frequencyAsked3 judges it, against the spectrum solved): -1 with \a
/// why where it does not read, or where it has none.
int snapshotAtFrequency3(const Solution3& s, const QString& text, QString* why)
{
    std::optional<double> f;
    if (s.spectral) {
        // (Over a spectrum: by ratio, a value in Hz among a Frequency Domain
        // step's of other physics too, a wavelength or a plain number among
        // the spectrum's alone.)
        bool hertz = false;
        f = frequencyAsked3(text, s, why, &hertz);
        if (!f) return -1;
        const int k = spectralSnapshotNear3(s, *f, hertz);
        if (k < 0) *why = QCoreApplication::translate("QucsControl", "the solution has no frequency's snapshot");
        return k;
    } else {
        // (A Frequency Domain step's: a frequency alone - a unit of another
        // kind refused, not read as Hz with a warning dropped: 1 V and
        // 1550 nm were each 1 kHz.)
        f = evaluateConstant(text, s.parameters().scope, Dim::of(0, 0, -1), why);
        if (const Expression e = Expression::compile(text, s.parameters().scope); f && !e.dim().isNone() && !(e.dim() == Dim::of(0, 0, -1))) {
            *why = QCoreApplication::translate("QucsControl", "its unit is %1, not a frequency's").arg(dimName(e.dim()));
            f.reset();
        } else if (f && !(*f > 0)) {
            *why = QCoreApplication::translate("QucsControl", "it must be more than 0");
            f.reset();
        }
    }
    if (!f) return -1;
    int k = -1;
    for (int i = 0; i < s.snapshotCount(); ++i)
        if (snapshotInFrequency3(s, i) && (k < 0 || std::abs(s.snapshotFrequency(i) - *f) < std::abs(s.snapshotFrequency(k) - *f))) k = i;
    if (k < 0) *why = QCoreApplication::translate("QucsControl", "the solution has no frequency's snapshot");
    return k;
}

/// 3D solution \a s's last frequency's snapshot (-1: none) - over a
/// spectrum, the spectrum's last, not a Frequency Domain step's of other
/// physics after it.
int lastInFrequency3(const Solution3& s)
{
    for (int i = s.snapshotCount() - 1; i >= 0; --i)
        if (snapshotInFrequency3(s, i) && !(s.spectral && s.snapshotFrequencyDomain(i))) return i;
    for (int i = s.snapshotCount() - 1; i >= 0; --i)
        if (snapshotInFrequency3(s, i)) return i;
    return -1;
}

/// 3D solution \a s's last output time, or its last snapshot where it has
/// none.
int lastInTime3(const Solution3& s)
{
    const std::vector<int> times = s.outputTimes();
    return times.empty() ? s.snapshotCount() - 1 : times.back();
}

/// Mode \a mode (from 1) of 3D solution \a s's last Eigenfrequency step:
/// its snapshot, or -1 with \a why.
int snapshotOfMode3(const Solution3& s, int mode, QString* why)
{
    int count = 0;
    const int first = lastModes3(s, &count);
    if (count == 0) {
        *why = QCoreApplication::translate("QucsControl", "the study solved has none");
        return -1;
    }
    if (mode < 1 || mode > count) {
        // (Two Eigenfrequency steps or more: the last's.)
        int all = 0;
        for (int i = 0; i < s.snapshotCount(); ++i) all += s.snapshotMode(i) ? 1 : 0;
        *why = all == count ? QCoreApplication::translate("QucsControl", "the study has %1 modes (from 1)").arg(count)
                            : QCoreApplication::translate("QucsControl", "the study's last Eigenfrequency step has %1 modes (from 1) - 'mode' picks among them")
                                  .arg(count);
        return -1;
    }
    return first + mode - 1;
}

/// Why 'time' is not a 3D solution's where its snapshots are not times
/// (empty where they are, or where it has none).
QString timeRefused3(const Solution3& s)
{
    if (s.snapshotCount() == 0 || s.timeDependent) return {};
    int modes = 0, frequencies = 0;
    for (int i = 0; i < s.snapshotCount(); ++i) {
        modes += s.snapshotMode(i) ? 1 : 0;
        frequencies += snapshotInFrequency3(s, i) ? 1 : 0;
    }
    if (modes == s.snapshotCount())
        return QCoreApplication::translate("QucsControl", "'time': the study solved is an Eigenfrequency study's - its modes are 'mode'");
    if (frequencies == s.snapshotCount() || modes == 0)
        return QCoreApplication::translate("QucsControl", "'time': the study solved is in frequency, not in time - its frequencies are 'frequency'");
    // (Steps of more than one kind, none in time.)
    return frequencies > 0
               ? QCoreApplication::translate("QucsControl", "'time': the study solved has no step in time - its modes are 'mode', its frequencies 'frequency'")
               : QCoreApplication::translate("QucsControl", "'time': the study solved has no step in time - its modes are 'mode'");
}

/// Why 'rest' is refused for 3D solution \a s with \a args (empty where it
/// is not): with a pick of another kind, or where it has no step at rest
/// after steps not in time.
QString restRefused3(const Solution3* s, const QJsonObject& args)
{
    for (const char* key : {"time", "frequency", "mode"})
        if (args.contains(QLatin1String(key)))
            return QCoreApplication::translate("QucsControl", "'rest' picks a snapshot of its own: not with '%1'").arg(QLatin1String(key));
    if (!s || lastAtRest3(*s) < 0)
        return QCoreApplication::translate("QucsControl", "'rest' picks a study's step at rest after steps not in time (modes, frequencies, "
                                                          "wavelengths): the study solved has none%1")
            .arg(s && s->timeDependent && s->snapshotCount() > 0 ? QCoreApplication::translate("QucsControl", " - a step at rest after one in time is its last output time")
                                                                 : QString());
    return {};
}

} // namespace

QJsonObject QucsControl::fem3Evaluate(Multiphysics3DDoc* doc, const QJsonObject& args)
{
    const QString expression = args.value(QLatin1String("expression")).toString().trimmed();
    if (expression.isEmpty()) return errorResult(tr("'expression': what is evaluated (ht.T, es.normE, ht.Tmax...)"));
    for (const char* key : {"step", "x", "state"})
        if (args.contains(QLatin1String(key)))
            return errorResult(tr("'%1' is a 2D model's: a 3D model's studies are at rest, in time, in frequency or over wavelengths ('frequency'), "
                                  "of eigenfrequencies ('mode') and swept.")
                                   .arg(QLatin1String(key)));
    if (args.contains(QLatin1String("frequency")) && !(doc->solution() && snapshotsInFrequency3(*doc->solution())))
        return errorResult(tr("'frequency' picks a study in frequency's solution (a Frequency Domain step's, an eigenmode expansion's wavelengths): "
                              "the study solved has none%1.")
                               .arg(doc->solution() && hasModes3(*doc->solution()) ? tr(" - its modes are 'mode'") : QString()));
    if (args.contains(QLatin1String("time")) && doc->solution())
        if (const QString why = timeRefused3(*doc->solution()); !why.isEmpty()) return errorResult(why);
    const Solutions3& set = doc->solutions();
    if (set.empty() || !doc->solution()) return errorResult(tr("The study is not solved yet: fem_solve solves it."));
    if (const QString study = args.value(QLatin1String("study")).toString(); !study.isEmpty() && study != doc->solution()->studyTag)
        return errorResult(tr("The study solved is %1: fem_solve study=%2 first.").arg(doc->solution()->studyTag, study));
    const bool all = args.value(QLatin1String("all")).toBool();
    // (A step at rest's after steps not in time: its snapshot.)
    const bool atRest = args.value(QLatin1String("rest")).toBool();
    if (atRest)
        if (const QString why = restRefused3(doc->solution().get(), args); !why.isEmpty()) return errorResult(why);
    QString why;
    const QJsonValue timeArg = args.contains(QLatin1String("frequency")) ? args.value(QLatin1String("frequency")) : args.value(QLatin1String("time"));
    const QString time = timeArg.isDouble() ? formatNumber(timeArg.toDouble(), 15) : timeArg.toString();
    // (An Eigenfrequency study's mode: from 1.)
    const bool hasMode = args.contains(QLatin1String("mode"));
    const int mode = args.value(QLatin1String("mode")).toInt(0);
    if (hasMode) {
        if (!hasModes3(*doc->solution()))
            return errorResult(tr("'mode' is an Eigenfrequency study's: the mode, from 1 - the study solved has none."));
        if (snapshotOfMode3(*doc->solution(), mode, &why) < 0) return errorResult(tr("'mode' %1: %2").arg(mode).arg(why));
    }
    // (A frequency of a study in frequency or over wavelengths: its snapshot
    // found below.)
    const QString picked = args.contains(QLatin1String("frequency")) ? QString() : time;
    std::vector<Instance3> at = all ? instances3(set, true) : instances3(set, false, args.value(QLatin1String("point")).toInt(0), picked, &why);
    if (at.empty()) return errorResult(why.isEmpty() ? tr("There is no such solution.") : why);
    if (!all && args.value(QLatin1String("point")).toInt(0) > int(set.size()))
        return errorResult(set.size() <= 1 ? tr("'point' %1: the study is not swept - it has one solution%2")
                                                 .arg(args.value(QLatin1String("point")).toInt())
                                                 .arg(hasModes3(*doc->solution()) ? tr(" (its modes are 'mode')") : QString())
                                           : tr("'point' %1: the sweep has %2 points (from 1)").arg(args.value(QLatin1String("point")).toInt()).arg(set.size()));
    // (In frequency or over wavelengths: the snapshot nearest the one asked,
    // at each point - with 'all' too, not every snapshot of each, the step at
    // rest's among them.)
    if (args.contains(QLatin1String("frequency"))) {
        std::vector<Instance3> each;
        for (Instance3 in : at) {
            if (!each.empty() && each.back().point == in.point) continue;
            // (None given: its last frequency's.)
            QString whyNot = tr("the solution has no frequency's snapshot");
            const Solution3& sp = *set[std::size_t(in.point)];
            in.snapshot = time.trimmed().isEmpty() ? lastInFrequency3(sp) : snapshotAtFrequency3(sp, time, &whyNot);
            if (in.snapshot < 0) return errorResult(tr("'frequency' %1: %2").arg(time, whyNot));
            if (all) {
                const double hz = sp.snapshotFrequency(in.snapshot);
                const QString f = sp.spectral && !sp.inHertz && !sp.snapshotFrequencyDomain(in.snapshot) ? QStringLiteral("λ = %1").arg(formatQuantity(299792458.0 / hz, Dim::length()))
                                                             : QStringLiteral("f = %1").arg(formatQuantity(hz, Dim::of(0, 0, -1)));
                in.label = set.size() > 1 ? tr("%1, %2").arg(sp.label, f) : f;
            }
            each.push_back(in);
        }
        at = std::move(each);
    }
    // ('time' given empty, not all: the last output time at each point -
    // not a mode nor a Frequency Domain step's after it.)
    if (!all && !hasMode && args.contains(QLatin1String("time")) && !args.contains(QLatin1String("frequency")) && time.trimmed().isEmpty())
        for (Instance3& in : at) in.snapshot = lastInTime3(*set[std::size_t(in.point)]);
    if (hasMode) {
        // (That mode alone, at each point.)
        std::vector<Instance3> each;
        for (Instance3 in : at) {
            if (!each.empty() && each.back().point == in.point) continue;
            QString whyNot;
            in.snapshot = snapshotOfMode3(*set[std::size_t(in.point)], mode, &whyNot);
            if (in.snapshot < 0) return errorResult(tr("'mode' %1: %2").arg(mode).arg(whyNot));
            if (all) in.label = set.size() > 1 ? tr("%1, mode %2").arg(set[std::size_t(in.point)]->label).arg(mode) : tr("mode %1").arg(mode);
            each.push_back(in);
        }
        at = std::move(each);
    }
    if (atRest) {
        // (Its step at rest's alone, at each point.)
        std::vector<Instance3> each;
        for (Instance3 in : at) {
            if (!each.empty() && each.back().point == in.point) continue;
            in.snapshot = lastAtRest3(*set[std::size_t(in.point)]);
            if (in.snapshot < 0) return errorResult(restRefused3(set[std::size_t(in.point)].get(), args));
            if (all) in.label = set.size() > 1 ? tr("%1, at rest").arg(set[std::size_t(in.point)]->label) : tr("at rest");
            each.push_back(in);
        }
        at = std::move(each);
    }
    const QString unitText = args.value(QLatin1String("unit")).toString();
    const int shownWas = doc->shownTime();
    QJsonArray values;
    QStringList errors;
    auto add = [&values, &errors, &unitText](const QString& label, const QString& name, double v, const Dim& dim, const QString& expr, const Scope& scope) {
        QString warning;
        DisplayUnit u = displayUnit(unitText, dim, &warning);
        if (u.name.isEmpty() && unitText.trimmed().isEmpty()) u = quotientUnit(expr, dim, scope);
        QJsonObject one{{QStringLiteral("name"), label.isEmpty() ? name : label + QStringLiteral(": ") + name}};
        insertValue(&one, shown(v, dim, u), v);
        values.append(one);
        if (!warning.isEmpty()) errors << warning;
    };
    const QJsonArray points = args.value(QLatin1String("at")).toArray();
    const QString over = args.value(QLatin1String("over")).toString();
    const QJsonObject along = args.value(QLatin1String("along")).toObject();
    for (const Instance3& in : at) {
        Solution3* s = select3(set, in);
        if (!s) continue;
        const QString label = all ? in.label : QString();
        const double k = s->mesh().unitScale;
        // (Several split by ';', each named if wanted - as the plane's are.)
        QList<NamedExpression> items;
        for (const QString& part : expression.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            NamedExpression item = namedExpression(part);
            item.name = item.name.trimmed();
            item.expression = item.expression.trimmed();
            if (!item.expression.isEmpty()) items << item;
        }
        if (!points.isEmpty() || !along.isEmpty()) {
            std::vector<Expression> compiled;
            for (const NamedExpression& item : std::as_const(items)) {
                compiled.push_back(Expression::compile(item.expression, s->scope()));
                if (!compiled.back().isValid()) return errorResult(tr("%1: %2").arg(item.expression, compiled.back().error()));
            }
            std::vector<Vec3> where;
            auto read = [](const QJsonValue& v, Vec3* p) {
                const QJsonArray c = v.toArray();
                if (c.size() != 3) return false;
                *p = Vec3{c[0].toDouble(), c[1].toDouble(), c[2].toDouble()};
                return true;
            };
            if (!along.isEmpty()) {
                Vec3 a, b;
                if (!read(along.value(QLatin1String("from")), &a) || !read(along.value(QLatin1String("to")), &b))
                    return errorResult(tr("'along': {\"from\": [x, y, z], \"to\": [x, y, z], \"points\": n} in the geometry's unit"));
                const int n = std::clamp(along.value(QLatin1String("points")).toInt(11), 2, 2001);
                for (int i = 0; i < n; ++i) {
                    const double t = double(i) / (n - 1);
                    where.push_back(Vec3{a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z)});
                }
            } else {
                for (const QJsonValue& pv : points) {
                    Vec3 p;
                    if (!read(pv, &p)) return errorResult(tr("'at': points [[x, y, z], ...] in the geometry's unit"));
                    where.push_back(p);
                }
            }
            for (const Vec3& p : where)
                for (int i = 0; i < int(items.size()); ++i) {
                    const QString name = tr("%1 at (%2, %3, %4)").arg(items[i].name, formatNumber(p.x, 6), formatNumber(p.y, 6), formatNumber(p.z, 6));
                    const std::optional<double> v = evaluateAt3(*s, compiled[std::size_t(i)], Vec3{p.x * k, p.y * k, p.z * k});
                    if (!v) {
                        errors << tr("%1: in no domain where it is defined").arg(name);
                        continue;
                    }
                    add(label, name, *v, compiled[std::size_t(i)].dim(), items[i].expression, s->scope());
                }
            continue;
        }
        if (!over.isEmpty()) {
            // As a Derived Values node of its kind evaluates it.
            if (over != QLatin1String("domain") && over != QLatin1String("boundary") && over != QLatin1String("edge"))
                return errorResult(tr("'over' is domain, boundary or edge"));
            const QString kind = args.value(QLatin1String("kind")).toString(QStringLiteral("integral"));
            if (kind != QLatin1String("integral") && kind != QLatin1String("average") && kind != QLatin1String("maximum") && kind != QLatin1String("minimum"))
                return errorResult(tr("'kind' is integral, average, maximum or minimum"));
            QJsonObject selection = args.value(QLatin1String("selection")).toObject();
            if (selection.isEmpty()) selection = QJsonObject{{QStringLiteral("all"), true}};
            for (const NamedExpression& item : std::as_const(items)) {
                FNode node = doc->model().make(kind);
                node.props.insert(QStringLiteral("level"), over);
                node.props.insert(QStringLiteral("selection"), selection);
                node.props.insert(QStringLiteral("expression"), item.expression);
                node.props.insert(QStringLiteral("unit"), unitText);
                const DerivedResult r = evaluateDerived3(*s, node);
                for (const DerivedValue& v : r.values) {
                    const QString name = item.name != item.expression ? item.name : tr("%1 of %2 over %3").arg(kind, v.name, over);
                    QJsonObject one{{QStringLiteral("name"), (label.isEmpty() ? QString() : label + QStringLiteral(": ")) + name}};
                    insertValue(&one, v.text, v.value);
                    values.append(one);
                }
                if (!r.error.isEmpty()) errors << r.error;
            }
            continue;
        }
        // Globals (several split by ';', each named if wanted), or a Derived
        // Values node's: its tag (each of its values) or tag.name (one).
        for (const QString& raw : expression.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            const NamedExpression item = namedExpression(raw);
            const QString text = item.expression.trimmed();
            const QString tag = text.section(QLatin1Char('.'), 0, 0), wanted = text.section(QLatin1Char('.'), 1);
            const FNode* node = doc->model().find(tag);
            if (node && node->kind() && node->kind()->group == QLatin1String("derived")) {
                const DerivedResult r = evaluateDerived3(*s, *node);
                for (const DerivedValue& v : r.values) {
                    if (!wanted.isEmpty() && v.name != wanted) continue;
                    QJsonObject one{{QStringLiteral("name"), (label.isEmpty() ? QString() : label + QStringLiteral(": ")) + tag + QLatin1Char('.') + v.name}};
                    insertValue(&one, v.text, v.value);
                    values.append(one);
                }
                if (!r.error.isEmpty()) errors << r.error;
                continue;
            }
            const Expression e = Expression::compile(text, s->scope());
            if (!e.isValid()) {
                errors << tr("%1: %2").arg(text, e.error());
                continue;
            }
            if (!e.isConstant()) {
                errors << tr("%1 varies over the model: give 'at' points, 'over' domains, faces or edges, or 'along' a line").arg(text);
                continue;
            }
            add(label, item.name, e.constant(), e.dim(), text, s->scope());
        }
    }
    // (The time the tab shows, shown again.)
    if (shownWas >= 0) doc->setShownTime(shownWas);
    errors.removeDuplicates();
    if (values.isEmpty()) return errorResult(errors.isEmpty() ? tr("No value.") : errors.join(QLatin1String("; ")));
    QJsonObject o{{QStringLiteral("expression"), expression}, {QStringLiteral("values"), values}};
    if (!errors.isEmpty()) o.insert(QStringLiteral("error"), errors.join(QLatin1String("; ")));
    if (args.contains(QLatin1String("reference"))) {
        QString refused;
        if (!femAgainstReference(o, values, expression, args.value(QLatin1String("reference")), doc->getDocName(), &refused)) return errorResult(refused);
    }
    return jsonResult(o);
}

QJsonObject QucsControl::fem3Plot(Multiphysics3DDoc* doc, const QJsonObject& args)
{
    for (const char* key : {"step", "sims", "x", "depth", "species", "active", "measured", "contours"})
        if (args.contains(QLatin1String(key)))
            return errorResult(tr("'%1' is a 2D model's: a 3D model's plots are its 3D Plot Groups' (surfaces, slices, isosurfaces).")
                                   .arg(QLatin1String(key)));
    if (const QString study = args.value(QLatin1String("study")).toString(); !study.isEmpty() && (!doc->solution() || study != doc->solution()->studyTag))
        return errorResult(tr("%1 is not the study solved: fem_solve study=%1 first.").arg(study));
    // ('rest' refused before any pick moves the view: with 'mode', the mode
    // was shown and the call then refused.)
    if (args.value(QLatin1String("rest")).toBool())
        if (const QString why = restRefused3(doc->solution().get(), args); !why.isEmpty()) return errorResult(why);
    // An eigenmode expansion's spectrum: its dataset written and shown.
    if (args.value(QLatin1String("spectrum")).toBool()) {
        QString why;
        const QString dat = doc->showSpectrum(true, &why);
        if (dat.isEmpty()) return errorResult(why);
        return jsonResult(QJsonObject{{QStringLiteral("spectrum"), QDir::toNativeSeparators(dat)},
                                      {QStringLiteral("shown"), tr("|S|² in dB of the first fed port mode against the wavelength, in its display "
                                                                   "(%1_spectrum.dpl); the dataset has every S-parameter's dB and phase and each port "
                                                                   "mode's index")
                                                                    .arg(QFileInfo(dat).completeBaseName().chopped(QStringLiteral("_spectrum").size()))}});
    }
    // The time, point and mode shown: those asked - each checked before any
    // is shown, the view left as it was where one is refused ('mode' showed
    // its mode, then 'frequency' or 'time' was refused).
    int pointTo = -1, shownTo = -1;
    std::shared_ptr<const Solution3> target = doc->solution();
    if (args.contains(QLatin1String("point"))) {
        const int point = args.value(QLatin1String("point")).toInt();
        // (One past the last refused - with no sweep, any past 1: not taken
        // without a word, the first shown still.)
        if (point > int(doc->solutions().size()))
            return errorResult(doc->solutions().size() <= 1
                                   ? tr("'point' %1: the study is not swept - it has one solution%2").arg(point).arg(
                                         doc->solution() && hasModes3(*doc->solution()) ? tr(" (its modes are 'mode')") : QString())
                                   : tr("'point' %1: the sweep has %2 points (from 1)").arg(point).arg(doc->solutions().size()));
        if (doc->solutions().size() > 1) {
            pointTo = point <= 0 ? int(doc->solutions().size()) - 1 : point - 1;
            target = doc->solutions()[std::size_t(pointTo)];
        }
    }
    if (args.contains(QLatin1String("mode"))) {
        if (!target || !hasModes3(*target)) return errorResult(tr("'mode' is an Eigenfrequency study's: the mode shown, from 1 - the study solved has none."));
        const int mode = args.value(QLatin1String("mode")).toInt();
        QString why;
        shownTo = snapshotOfMode3(*target, mode, &why);
        if (shownTo < 0) return errorResult(tr("'mode' %1: %2").arg(mode).arg(why));
    }
    // (A step at rest's after steps not in time: its snapshot - neither a
    // frequency nor a time, nor reached by them.)
    if (args.value(QLatin1String("rest")).toBool()) {
        shownTo = target ? lastAtRest3(*target) : -1;
        if (shownTo < 0) return errorResult(restRefused3(target.get(), args));
    }
    // (A study in frequency's snapshot: the one nearest the frequency asked -
    // over wavelengths, a wavelength too.)
    if (args.contains(QLatin1String("frequency"))) {
        if (!target || !snapshotsInFrequency3(*target))
            return errorResult(tr("'frequency' picks a study in frequency's solution shown (a Frequency Domain step's, an eigenmode expansion's "
                                  "wavelengths): the study solved has none%1.")
                                   .arg(target && hasModes3(*target) ? tr(" - its modes are 'mode'") : QString()));
        const QJsonValue v = args.value(QLatin1String("frequency"));
        const QString text = v.isDouble() ? formatNumber(v.toDouble(), 15) : v.toString();
        QString why;
        // (None given: its last frequency's.)
        shownTo = text.trimmed().isEmpty() ? lastInFrequency3(*target) : snapshotAtFrequency3(*target, text, &why);
        if (shownTo < 0) return errorResult(tr("'frequency' %1: %2").arg(text, why));
    }
    if (args.contains(QLatin1String("time")) && target)
        if (const QString why = timeRefused3(*target); !why.isEmpty()) return errorResult(why);
    if (args.contains(QLatin1String("time")) && target && target->snapshotCount() > 0) {
        const QJsonValue v = args.value(QLatin1String("time"));
        const QString text = v.isDouble() ? formatNumber(v.toDouble(), 15) : v.toString();
        // (Empty: the last output time - not a mode nor a Frequency Domain
        // step's after it.)
        if (text.trimmed().isEmpty()) shownTo = lastInTime3(*target);
        else {
            QString why;
            const std::optional<double> t = evaluateConstant(text, doc->parameters()->scope, Dim::of(0, 0, 1), &why);
            if (!t) return errorResult(tr("'time' %1: %2").arg(text, why));
            shownTo = target->snapshotAt(*t);
        }
    }
    // (What is shown, and how, checked as well before the view moves: a
    // 'show', an expression, a plot group or a camera refused after the
    // point and mode were shown left them shown.)
    {
        const QString show = args.value(QLatin1String("show")).toString();
        const QString plot = args.value(QLatin1String("plot")).toString().trimmed();
        if (!show.isEmpty() && show != QLatin1String("geometry") && show != QLatin1String("mesh") && show != QLatin1String("solution"))
            return errorResult(tr("'show' is geometry, mesh or solution"));
        if (show.isEmpty() && args.contains(QLatin1String("expression"))) {
            if (!target) return errorResult(tr("Not solved yet: fem_solve first."));
            const QString expression = args.value(QLatin1String("expression")).toString().trimmed();
            if (const Expression e = Expression::compile(expression, target->scope()); !e.isValid()) return errorResult(tr("%1: %2").arg(expression, e.error()));
        }
        // (A plot group asked is shown after a 'show' too; an expression's own
        // takes its place.)
        if (!plot.isEmpty() && (!show.isEmpty() || !args.contains(QLatin1String("expression")))) {
            const FNode* g = doc->model().find(plot);
            if (!g || g->type != QLatin1String("plotgroup3d")) return errorResult(tr("there is no 3D plot group %1").arg(plot));
            if (!target) return errorResult(tr("%1: not solved yet - Compute first").arg(g->name()));
        }
        if (const QString camera = args.value(QLatin1String("camera")).toString();
            !camera.isEmpty() && !QStringList{QStringLiteral("top"), QStringLiteral("front"), QStringLiteral("side"), QStringLiteral("iso")}.contains(camera))
            return errorResult(tr("'camera' is top, front, side or iso"));
        if (args.contains(QLatin1String("zoom")) && !(args.value(QLatin1String("zoom")).toDouble(1) > 0))
            return errorResult(tr("'zoom' is a factor more than 0 (2: twice as near)"));
        // (The animation's file: named, and one it may write - what it shows
        // is checked as it is written.)
        if (args.contains(QLatin1String("animation"))) {
            const QString given = args.value(QLatin1String("animation")).toString().trimmed();
            if (given.isEmpty()) return errorResult(tr("'animation' is the file the animation is written to (an animated PNG: name.png)"));
            const QString beside = doc->getDocName().isEmpty() ? QucsSettings.QucsWorkDir.absolutePath() : QFileInfo(doc->getDocName()).absolutePath();
            const QString file = QFileInfo(given).isAbsolute() ? QDir::cleanPath(given) : QDir::cleanPath(QDir(beside).filePath(given));
            if (const QString why = unaskedWrite(file); !why.isEmpty()) return errorResult(why);
            // (Its folder too: one not there made as the file is written - as
            // a model's is -, so here only whether it can be: the nearest
            // folder there a folder it may write in. Made now, it stayed
            // behind empty when the animation then refused.)
            if (QFileInfo(file).isDir())
                return errorResult(tr("%1 is a folder: 'animation' is the file the animation is written to (name.png)").arg(QDir::toNativeSeparators(file)));
            // (A link to nothing stops the walk too - exists() follows links,
            // and the folder above passed for it.)
            const QString folder = QFileInfo(file).absolutePath();
            QString there = folder;
            while (!QFileInfo::exists(there) && !QFileInfo(there).isSymLink() && QFileInfo(there).absolutePath() != there) there = QFileInfo(there).absolutePath();
#if defined(Q_OS_WIN) && QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
            // (On Windows a folder's isWritable() otherwise says only that it
            // is there: its ACL asked instead - where the animation's own
            // folder is there alone. The ACL is asked whether files may be
            // made in it, not folders: a drive's root lets a user make
            // folders, not files, so a folder to be made under it was
            // refused though it would be made and written in.)
            std::optional<QNtfsPermissionCheckGuard> acl;
            if (there == folder) acl.emplace();
#endif
            if (!QFileInfo(there).isDir() || !QFileInfo(there).isWritable())
                return errorResult(there == folder ? tr("%1 is not a folder it may write in - the animation is not written.").arg(QDir::toNativeSeparators(folder))
                                                   : tr("The folder %1 cannot be made: %2 is not a folder it may write in - the animation is not written.")
                                                         .arg(QDir::toNativeSeparators(folder), QDir::toNativeSeparators(there)));
        }
    }
    if (pointTo >= 0) doc->setShownPoint(pointTo);
    if (shownTo >= 0) doc->setShownTime(shownTo);
    QString shownWhat;
    bool reused3 = false;
    const QString show = args.value(QLatin1String("show")).toString();
    QString group = args.value(QLatin1String("plot")).toString().trimmed();
    if (!show.isEmpty()) {
        if (show == QLatin1String("geometry")) doc->showGeometry();
        else if (show == QLatin1String("mesh")) doc->showMesh();
        else if (show == QLatin1String("solution")) doc->showSolution();
        else return errorResult(tr("'show' is geometry, mesh or solution"));
        shownWhat = show;
    } else if (args.contains(QLatin1String("expression"))) {
        // A 3D plot group of it made: its surface (unless 'surface' false),
        // its slices, isosurfaces and clip - one step of Undo.
        if (!doc->solution()) return errorResult(tr("Not solved yet: fem_solve first."));
        const QString expression = args.value(QLatin1String("expression")).toString().trimmed();
        const Expression e = Expression::compile(expression, doc->solution()->scope());
        if (!e.isValid()) return errorResult(tr("%1: %2").arg(expression, e.error()));
        Model m = doc->model();
        FNode g = m.make(QStringLiteral("plotgroup3d"));
        g.label = args.value(QLatin1String("title")).toString(expression).trimmed();
        const QJsonObject clip = args.value(QLatin1String("clip")).toObject();
        for (const char* axis : {"x", "y", "z"})
            if (clip.contains(QLatin1String(axis))) {
                g.props.insert(QStringLiteral("clip"), QString::fromLatin1(axis));
                const QJsonValue at = clip.value(QLatin1String(axis));
                g.props.insert(QStringLiteral("clipat"), at.isDouble() ? formatNumber(at.toDouble(), 15) : at.toString());
            }
        const FNode* added = m.add(m.results().tag, g);
        if (!added) return errorResult(tr("No plot group could be made."));
        const QString tag = added->tag;
        auto plot = [&m, &args, &expression, &tag](const QString& type, const QJsonObject& props) {
            FNode p = m.make(type);
            p.props.insert(QStringLiteral("expression"), expression);
            if (args.contains(QLatin1String("unit"))) p.props.insert(QStringLiteral("unit"), args.value(QLatin1String("unit")).toString());
            if (args.contains(QLatin1String("colors"))) p.props.insert(QStringLiteral("colors"), args.value(QLatin1String("colors")).toString());
            for (auto it = props.begin(); it != props.end(); ++it) p.props.insert(it.key(), it.value());
            m.add(tag, p);
        };
        if (args.value(QLatin1String("surface")).toBool(true)) plot(QStringLiteral("surface"), {});
        // Slices: [{"z": 1.5}, {"x": [0, 2]}] - at coordinates of the
        // geometry's unit.
        for (const QJsonValue& sv : args.value(QLatin1String("slices")).toArray()) {
            const QJsonObject so = sv.toObject();
            for (const char* axis : {"x", "y", "z"}) {
                if (!so.contains(QLatin1String(axis))) continue;
                const QJsonValue at = so.value(QLatin1String(axis));
                QStringList list;
                if (at.isArray())
                    for (const QJsonValue& one : at.toArray()) list << (one.isDouble() ? formatNumber(one.toDouble(), 15) : one.toString());
                else list << (at.isDouble() ? formatNumber(at.toDouble(), 15) : at.toString());
                plot(QStringLiteral("slice"), {{QStringLiteral("plane"), QString::fromLatin1(axis)}, {QStringLiteral("entry"), QStringLiteral("values")},
                                               {QStringLiteral("at"), list.join(QStringLiteral(", "))}});
            }
        }
        // Isosurfaces: a number of levels, or their values (in the unit shown).
        const QJsonValue iso = args.value(QLatin1String("isosurfaces"));
        if (iso.isDouble()) plot(QStringLiteral("isosurface"), {{QStringLiteral("entry"), QStringLiteral("count")}, {QStringLiteral("levels"), std::clamp(iso.toInt(), 1, 100)}});
        else if (iso.isArray()) {
            QStringList list;
            for (const QJsonValue& one : iso.toArray()) list << (one.isDouble() ? formatNumber(one.toDouble(), 15) : one.toString());
            plot(QStringLiteral("isosurface"), {{QStringLiteral("entry"), QStringLiteral("values")}, {QStringLiteral("values"), list.join(QStringLiteral(", "))}});
        }
        // (The same plots there already: shown, not made again.)
        if (const QString again = samePlotGroup(doc->model(), *m.find(tag)); !again.isEmpty()) {
            group = again;
            reused3 = true;
        } else {
            doc->setModel(m, tr("Plot %1").arg(expression));
            group = tag;
        }
    }
    if (!group.isEmpty()) {
        QString why;
        if (!doc->showPlotGroup(group, &why)) return errorResult(why);
        if (const FNode* g = doc->model().find(group)) shownWhat = g->name();
    }
    // The camera: a preset, or a direction (degrees) and a zoom.
    const QString camera = args.value(QLatin1String("camera")).toString();
    if (!camera.isEmpty()) {
        static const QHash<QString, View3D::Preset> presets{{QStringLiteral("top"), View3D::Preset::Top},
                                                            {QStringLiteral("front"), View3D::Preset::Front},
                                                            {QStringLiteral("side"), View3D::Preset::Side},
                                                            {QStringLiteral("iso"), View3D::Preset::Iso}};
        if (!presets.contains(camera)) return errorResult(tr("'camera' is top, front, side or iso"));
        doc->view()->viewFrom(presets.value(camera));
    }
    // (Perspective or orthographic: before the zoom, which fits the view.)
    if (args.contains(QLatin1String("perspective"))) {
        // (Of another type: refused by the schema's check before this.)
        doc->view()->setPerspective(args.value(QLatin1String("perspective")).toBool());
        doc->view()->fit();
    }
    if (args.contains(QLatin1String("azimuth")) || args.contains(QLatin1String("elevation")))
        doc->view()->setDirection(args.value(QLatin1String("azimuth")).toDouble(doc->view()->azimuth()),
                                  args.value(QLatin1String("elevation")).toDouble(doc->view()->elevation()));
    if (args.contains(QLatin1String("zoom"))) {
        const double z = args.value(QLatin1String("zoom")).toDouble(1);
        if (!(z > 0)) return errorResult(tr("'zoom' is a factor more than 0 (2: twice as near)"));
        doc->view()->fit();
        doc->view()->zoomBy(z);
    }
    // What is shown animated, written as an animated PNG: beside the model,
    // or as named.
    QString animation;
    int animationFrames = 0;
    if (args.contains(QLatin1String("animation"))) {
        const QString given = args.value(QLatin1String("animation")).toString().trimmed();
        if (given.isEmpty()) return errorResult(tr("'animation' is the file the animation is written to (an animated PNG: name.png)"));
        const QString beside = doc->getDocName().isEmpty() ? QucsSettings.QucsWorkDir.absolutePath() : QFileInfo(doc->getDocName()).absolutePath();
        animation = QFileInfo(given).isAbsolute() ? QDir::cleanPath(given) : QDir::cleanPath(QDir(beside).filePath(given));
        if (const QString why = unaskedWrite(animation); !why.isEmpty()) return errorResult(why);
        const int frames = args.value(QLatin1String("frames")).toInt(0);
        if (const QString why = doc->exportAnimation(animation, frames); !why.isEmpty()) return errorResult(why);
        animationFrames = doc->animationFrames();
        if (doc->animationKind() == Multiphysics3DDoc::Animation::Phase && frames > 0) animationFrames = std::clamp(frames, 2, 360);
    }
    if (shownWhat.isEmpty()) {
        if (camera.isEmpty() && !args.contains(QLatin1String("azimuth")) && !args.contains(QLatin1String("elevation")) && !args.contains(QLatin1String("zoom"))
            && !args.contains(QLatin1String("perspective")) && !args.contains(QLatin1String("animation")) && !args.contains(QLatin1String("time")) && !args.contains(QLatin1String("point"))
            && !args.contains(QLatin1String("mode")) && !args.contains(QLatin1String("frequency")) && !args.contains(QLatin1String("rest"))) {
            QStringList groups;
            for (const FNode& c : doc->model().results().children)
                if (c.type == QLatin1String("plotgroup3d")) groups << QStringLiteral("%1 (%2)").arg(c.tag, c.name());
            return errorResult(tr("What to show: 'plot' a 3D plot group (%1), 'expression' one made of it, or 'show' geometry, mesh or solution.")
                                   .arg(groups.isEmpty() ? tr("none yet") : groups.join(QStringLiteral(", "))));
        }
        shownWhat = doc->show() == Multiphysics3DDoc::Show::Plot ? doc->model().find(doc->plotGroup())->name()
                    : doc->show() == Multiphysics3DDoc::Show::Solution ? tr("the solution")
                    : doc->show() == Multiphysics3DDoc::Show::Mesh ? tr("the mesh") : tr("the geometry");
    }
    QJsonObject o{{QStringLiteral("shown"), shownWhat},
                  {QStringLiteral("camera"), QJsonObject{{QStringLiteral("azimuth"), doc->view()->azimuth()},
                                                         {QStringLiteral("elevation"), doc->view()->elevation()},
                                                         {QStringLiteral("perspective"), doc->view()->perspective()}}},
                  {QStringLiteral("picture"), tr("screenshot takes a picture of it")}};
    if (doc->show() == Multiphysics3DDoc::Show::Plot) o.insert(QStringLiteral("plot group"), doc->plotGroup());
    if (!animation.isEmpty())
        o.insert(QStringLiteral("animation"),
                 QJsonObject{{QStringLiteral("file"), QDir::toNativeSeparators(animation)},
                             {QStringLiteral("frames"), animationFrames},
                             {QStringLiteral("of"), doc->animationKind() == Multiphysics3DDoc::Animation::Phase ? tr("the cycle") : tr("the snapshots")}});
    if (reused3) o.insert(QStringLiteral("reused"), tr("%1 has these plots already: shown, not made again").arg(group));
    if (doc->view()->legend().shown)
        o.insert(QStringLiteral("legend"), QJsonObject{{QStringLiteral("title"), doc->view()->legend().title},
                                                       {QStringLiteral("from"), doc->view()->legend().low},
                                                       {QStringLiteral("to"), doc->view()->legend().high},
                                                       {QStringLiteral("SI"), QJsonArray{doc->plotRange().first, doc->plotRange().second}}});
    // (Another plot's colours - streamlines after a surface -: a legend each.)
    if (doc->view()->legend().shown && !doc->view()->legend().more.empty()) {
        QJsonArray more;
        for (const View3D::Legend& l : doc->view()->legend().more)
            more.append(QJsonObject{{QStringLiteral("title"), l.title}, {QStringLiteral("from"), l.low}, {QStringLiteral("to"), l.high}});
        o.insert(QStringLiteral("more legends"), more);
    }
    // (Which snapshot is shown, as its study has them: an output time, a
    // mode, a wavelength or a frequency.)
    if (const auto s = doc->solution(); s && s->snapshotCount() > 0) {
        const int k = s->selected();
        if (s->snapshotMode(k))
            o.insert(QStringLiteral("mode"), QJsonObject{{QStringLiteral("mode"), s->snapshotModeNumber(k)},
                                                         {QStringLiteral("frequency"), formatQuantity(s->snapshotFrequency(k), Dim::of(0, 0, -1))}});
        // (A step at rest's own, after modes, a Frequency Domain step's or
        // a spectrum's: no output time nor frequency, as the time box says.)
        else if (s->snapshotAtRest(k)) o.insert(QStringLiteral("at rest"), true);
        else if (s->spectral && s->snapshotFrequencyDomain(k)) o.insert(QStringLiteral("frequency"), formatQuantity(s->snapshotFrequency(k), Dim::of(0, 0, -1)));
        else if (s->spectral && s->inHertz) o.insert(QStringLiteral("frequency"), formatQuantity(s->snapshotFrequency(k), Dim::of(0, 0, -1)));
        else if (s->spectral) o.insert(QStringLiteral("wavelength"), formatQuantity(299792458.0 / s->snapshotFrequency(k), Dim::length()));
        else if (s->snapshotFrequencyDomain(k)) o.insert(QStringLiteral("frequency"), formatQuantity(s->snapshotFrequency(k), Dim::of(0, 0, -1)));
        else o.insert(QStringLiteral("time"), formatQuantity(s->time(), Dim::of(0, 0, 1)));
    }
    if (doc->solutions().size() > 1 && doc->solution()) o.insert(QStringLiteral("point"), doc->solution()->label);
    if (!doc->plotProblems().isEmpty()) o.insert(QStringLiteral("problems"), QJsonArray::fromStringList(doc->plotProblems()));
    return jsonResult(o);
}

QJsonObject QucsControl::fem3Export(Multiphysics3DDoc* doc, const QJsonObject& args)
{
    if (args.contains(QLatin1String("copy"))) return errorResult(tr("'copy' is a 2D line's Qucs part; a 3D model exports VTU and Field on a Grid."));
    const QString tag = args.value(QLatin1String("export")).toString().trimmed();
    const FNode* exports = doc->model().results().child(QStringLiteral("exports"));
    if (tag.isEmpty()) {
        QStringList list;
        if (exports)
            for (const FNode& e : exports->children) list << QStringLiteral("%1 (%2)").arg(e.name(), e.tag);
        return errorResult(tr("Which export? 'export': %1 - fem_edit adds one under \"exports\" (vtu, fieldexport).")
                               .arg(list.isEmpty() ? tr("none yet") : list.join(QStringLiteral(", "))));
    }
    QString why;
    const QString path = doc->runExport(tag, &why, [this](const QString& file) { return unaskedWrite(file); });
    if (path.isEmpty()) return errorResult(why);
    QFile f(path);
    QString head;
    if (f.open(QIODevice::ReadOnly)) {
        const QByteArray bytes = f.read(1500);
        if (bytes.startsWith("\x93NUMPY") && bytes.size() > 10) {
            const int length = quint8(bytes[8]) | (quint8(bytes[9]) << 8);
            head = QString::fromLatin1(bytes.mid(10, length)).trimmed();
        } else {
            head = QString::fromUtf8(bytes);
        }
    }
    QJsonObject o{{QStringLiteral("written"), QDir::toNativeSeparators(path)}, {QStringLiteral("begins"), head}};
    if (!doc->messages().isEmpty()) o.insert(QStringLiteral("said"), doc->messages().last());
    return jsonResult(o);
}

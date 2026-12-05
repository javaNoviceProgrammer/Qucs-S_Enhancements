/***************************************************************************
                           abstractspicekernel.h
                             ----------------
    begin                : Sat Jan 10 2015
    copyright            : (C) 2015 by Vadim Kuznetsov
    email                : ra3xdh@gmail.com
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

#include "abstractspicekernel.h"
#include "oppoint.h"
#include "ngstatistics.h"
#include "ngsweep.h"
#include "datasetfile.h"
#include "misc.h"
#include "main.h"
#include "../paintings/id_text.h"
#include "dialogs/sweepdialog.h"
#include "components/subcircuit.h"
#include "wire.h"


#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QPlainTextEdit>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <memory>

/*!
  \file abstractspicekernel.cpp
  \brief Implementation of the AbstractSpiceKernel class
*/


/*!
 * \brief AbstractSpiceKernel::AbstractSpiceKernel class constructor
 * \param schematic Schematic that should be simulated with Spice-compatible
 *        simulator
 * \param parent Parent object
 */
AbstractSpiceKernel::AbstractSpiceKernel(Schematic *schematic, QObject *parent) :
    QObject(parent),
    a_workdir(),
    a_simulator_cmd(),
    a_simulator_parameters(),
    a_output(),
    a_simProcess(new QProcess(this)),
    a_console(nullptr),
    a_sims(),
    a_vars(),
    a_output_files(),
    a_DC_OP_only(schematic->getShowBias() == 0 ? true : false),
    a_needsPrefix(false),
    a_schematic(schematic),
    a_parseFourTHD(false),
    a_parsePZzeros(false)
{
    if (!checkDCSimulation()) { // Run Show bias mode automatically
        a_DC_OP_only = true;      // If schematic contains DC simulation only
        a_schematic->setShowBias(0);
    }

    // Enforce dataset prefix from config:
    a_needsPrefix = QucsSettings.alwaysPrefixDataset;

    a_workdir = misc::scratchDirFor(schematic != nullptr ? schematic->getDocName() : QString());
    QFileInfo inf(a_workdir);
    if (!inf.exists()) {
        QDir dir;
        dir.mkpath(a_workdir);
    }

    a_simProcess->setProcessChannelMode(QProcess::MergedChannels);
    // (Killed with what it starts: mpirun's ranks, a script's simulator.)
    misc::ownProcessGroup(a_simProcess);
    connect(a_simProcess,SIGNAL(finished(int)),this,SLOT(slotFinished()));
    connect(a_simProcess,SIGNAL(readyRead()),this,SLOT(slotProcessOutput()));
    connect(a_simProcess,SIGNAL(errorOccurred(QProcess::ProcessError)),this,SLOT(slotErrors(QProcess::ProcessError)));
    connect(this,SIGNAL(destroyed()),this,SLOT(killThemAll()));

}


AbstractSpiceKernel::~AbstractSpiceKernel()
{
    killThemAll();
}

void AbstractSpiceKernel::killThemAll()
{
    misc::killProcessGroup(a_simProcess);
}

/*!
 * \brief AbstractSpiceKernel::prepareSpiceNetlist Fill components nodes
 *        with approate node numbers
 * \param stream QTextStream that associated with spice netlist file
 * \param xyce Default is false. Should be set in true if netlist is
 *        prepared for Xyce simulator. For Ngspice should be false.
 * \return Returns true if success, false if netlist preparation fails
 */
bool AbstractSpiceKernel::prepareSpiceNetlist(QTextStream &stream, bool isSubckt)
{
    QStringList collect;
    QPlainTextEdit *err = new QPlainTextEdit;
    if (a_schematic->prepareNetlist(stream,collect,err)==-10) { // Broken netlist
        a_output.append(err->toPlainText());
        delete err;
        // The subcircuits and libraries taken in before it gave up: forgotten.
        // Kept, the next netlist took them for written and left them out - a
        // library part that could not be loaded went missing without a word.
        if (!isSubckt) a_schematic->clearSignalsAndFileList();
        return false;
    }
    delete err;
    if (isSubckt) a_schematic->clearSignals();
    else a_schematic->clearSignalsAndFileList(); // for proper build of subckts
    return true; // TODO: Add feature to determine ability of spice simulation
}


/*!
 * \brief AbstractSpiceKernel::checkSchematic Check SPICE-compatibility of
 *        all components.
 * \param incompat[out] QStringList filled by incompatible components names
 * \return true --- All components are SPICE-compatible; false --- otherwise
 */
bool AbstractSpiceKernel::checkSchematic(QStringList &incompat)
{
    incompat.clear();
    for(Component *pc : a_schematic->a_DocComps) {
        // An optimization is run by Qucs (SimulationRun), not the simulator.
        if (pc->Model == ".Opt") continue;
        if ((!pc->isEquation)&&!(pc->isProbe)) {
            if (pc->SpiceModel.isEmpty() && pc->isActive) incompat.append(pc->Name);
        }
    }

    return incompat.isEmpty();
}

/*!
 * \brief AbstractSpiceKernel::checkGround Check if schematic contain at least one ground.
 * \return True if ground found, false otherwise
 */
bool AbstractSpiceKernel::checkGround()
{
    // Not asked for (Simulators Settings): the netlist goes as it is, and
    // the simulator says what it thinks of a circuit without node 0.
    // A ground symbol that is not active (off or shorted) names no node
    // gnd in the netlist: it is no ground.
    if (!QucsSettings.RequireGround) return true;
    // No circuit at all - a Touchstone data block reading a file, alone -:
    // nothing to ground.
    const bool circuit = std::ranges::any_of(a_schematic->a_DocComps, [](auto* c) {
        return !c->isSimulation && !c->Ports.isEmpty() && c->isActive == COMP_IS_ACTIVE;
    });
    const bool data = std::ranges::any_of(a_schematic->a_DocComps, [](auto* c) {
        return c->Model == QLatin1String(".SNP") && c->isActive == COMP_IS_ACTIVE;
    });
    if (!circuit && data) return true;
    return std::ranges::any_of(
        a_schematic->a_DocComps,
        [](auto* c) { return c->Model == "GND" && c->isActive == COMP_IS_ACTIVE; });
}

bool AbstractSpiceKernel::checkSimulations()
{
    if (a_DC_OP_only) return true;

    return std::ranges::any_of(
        a_schematic->a_DocComps,
        [](auto* c) { return c->isSimulation; });
}

bool AbstractSpiceKernel::checkDCSimulation()
{
    return true;  // DC OP is now saved in the dataset

    //if (a_DC_OP_only) return true;
    //bool r = false;
    //for(Component *pc = a_schematic->a_DocComps.first(); pc != 0; pc = a_schematic->a_DocComps.next()) {
    //    if (!pc->isActive) continue;
    //    if (pc->isSimulation && pc->Model != ".DC") {
    //        r = true;
    //        break;
    //    }
    //}
    //return r;
}

/*!
 * \brief AbstractSpiceKernel::startNetlist Outputs .PARAM , .GLOABAL_PARAM,
 *        and .OPTIONS sections to netlist. These sections are placed on schematic
 *        directly or converted form Equation components. Then outputs common
 *        components to netlist.
 * \param stream QTextStream that associated with spice netlist file
 * \param xyce Default is false. Should be set in true if netlist is
 *        prepared for Xyce simulator. For Ngspice should be false.
 */
void AbstractSpiceKernel::startNetlist(QTextStream &stream, spicecompat::SpiceDialect dialect)
{
        QString s;

        // User-defined functions
        for(Component *pc : a_schematic->a_DocComps) {
            if ((pc->SpiceModel==".FUNC")||
                (pc->SpiceModel=="INCLSCR")) {
                s = pc->getExpression(dialect);
                stream<<s;
            }
        }

        // create .IC from wire labels
        QStringList wire_labels;
        for(Wire *pw : a_schematic->a_DocWires) {
            if (pw->hasLabel()) {
                QString label = pw->label()->Name;
                if (!wire_labels.contains(label)) wire_labels.append(label);
                else continue;
                QString ic = pw->label()->initValue;
                if (!ic.isEmpty()) {
                    QString ic_str = QStringLiteral(".IC v(%1)=%2\n").arg(label).arg(ic);
                    stream<<ic_str;
                }
            }
        }
        for(Node *pn : a_schematic->a_DocNodes) {
            Conductor *pw = (Conductor*) pn;
            if (pw->hasLabel()) {
                QString label = pw->label()->Name;
                if (!wire_labels.contains(label)) wire_labels.append(label);
                else continue;
                QString ic = pw->label()->initValue;
                if (!ic.isEmpty()) {
                    QString ic_str = QStringLiteral(".IC v(%1)=%2\n").arg(label).arg(ic);
                    stream<<ic_str;
                }
            }
        }

        // Parameters, Initial conditions, Options
        stream<<a_extraParameters;
        for(Component *pc : a_schematic->a_DocComps) {
            if (pc->isEquation) {
                s = pc->getExpression(dialect);
                stream<<s;
            }
        }

        // Components
        for(Component *pc : a_schematic->a_DocComps) {
          if(a_schematic->getIsAnalog() &&
             !(pc->isSimulation) &&
             !(pc->isEquation)) {
            s = pc->getSpiceNetlist(dialect);
            stream<<s;
          }
        }

        // Modelcards
        for(Component *pc : a_schematic->a_DocComps) {
            if (pc->SpiceModel==".MODEL") {
                s = pc->getSpiceModel();
                stream<<s;
            }
        }
        // And its own (Document Settings > Library: its Verilog-A device's
        // .model), at the top of the netlist - a subcircuit's after its
        // .ENDS (createSubNetlist()).
        if (!a_writingSubcircuit) stream<<Schematic::modelCardsOf(a_schematic->getModelCards());
}

/*!
 * \brief AbstractSpiceKernel::createNetlist Writes netlist in stream TextStream.
 *        This is overloaded method. Should be reimplemted for Ngspice and Xyce.
 */
void AbstractSpiceKernel::createNetlist(QTextStream&, int ,QStringList&,
                                        QStringList&, QStringList &)
{

}

/*!
 * \brief AbstractSpiceKernel::createSubNetlist Output Netlist with
 *        Subcircuit header .SUBCKT
 * \param stream QTextStream that associated with spice netlist file
 * \param xyce Default is false. Should be set in true if netlist is
 *        prepared for Xyce simulator. For Ngspice should be false.
 */
void AbstractSpiceKernel::createSubNetlist(QTextStream &stream, bool lib)
{
    QString header;
    QString f = misc::properFileName(a_schematic->getDocName());
    header = QStringLiteral(".SUBCKT %1 ").arg(misc::properName(f));

    QList< QPair<int,QString> > ports;
    // A library's model starts on the line after its <Spice> tag, before
    // the subcircuits this one places: written after them, the newline left
    // the first .SUBCKT on the tag's line, which libraries were read without.
    if (lib) stream<<"\n";
    if(!prepareSpiceNetlist(stream,true)) {
        emit finished();
        emit errors(QProcess::FailedToStart);
        return;
    } // Unable to perform spice simulation
    for(Component *pc : a_schematic->a_DocComps) {
        if (pc->Model=="Port") {
            ports.append(qMakePair(pc->Props.first()->Value.toInt(),
                                   pc->Ports.first()->Connection->Name));
        }
    }
    std::sort(ports.begin(), ports.end());
    // A library's: a first pin, gnd, that its parts tie to the circuit's
    // ground, when the settings ask for it (LibraryGroundPin) or the
    // subcircuit does (its Library Export, or Document Settings > Library)
    // - nothing in here needs it, the subcircuit's ground being the
    // circuit's 0.
    if (lib && a_schematic->libraryGroundPin()) header += " gnd ";
    // Each port a node of its own on the line. A second port on a net (a
    // pass-through) named it twice, and a port on the subcircuit's ground
    // named gnd: ngspice tied one of them and left the other open, or the
    // global ground. Such a port gets a node of its own, joined to its net
    // by next to no resistance, as a shorted part is (Component::
    // getSpiceNetlist) - a 0 V source was a loop of sources where the
    // parent grounds the pin too.
    QSet<QString> taken;
    for (Node* pn : a_schematic->a_DocNodes) taken.insert(pn->Name.toLower());
    QStringList used, joins;
    for (const auto& pp : ports) {
        QString node = pp.second;
        const bool ground = node.compare(QLatin1String("gnd"), Qt::CaseInsensitive) == 0 || node == QLatin1String("0");
        if (ground || used.contains(node, Qt::CaseInsensitive)) {
            QString own;
            for (int n = 1; own.isEmpty() || taken.contains(own.toLower()); ++n)
                own = QStringLiteral("_port%1_%2").arg(pp.first).arg(n);
            taken.insert(own.toLower());
            joins << QStringLiteral("R_qucsport%1 %2 %3 1e-12\n").arg(joins.size() + 1).arg(own, ground ? QStringLiteral("0") : node);
            node = own;
        }
        used << node;
        header += node + " ";
    }

    for(Painting* pai : a_schematic->a_SymbolPaints)
      if(pai->Name == ".ID ") {
        ID_Text *pid = (ID_Text*)pai;
        for (const auto& sub_param : pid->subParameters) {
            header += sub_param->name + " "; // keep 'Name' unchanged
          //(*tstream) << " " << s.replace("=", "=\"") << '"';
        }
        break;
      }

    header += "\n";
    stream<<header;

    const spicecompat::SpiceDialect dialect(
            QucsSettings.DefaultSimulator == spicecompat::simXyce ? spicecompat::SPICEXyce : spicecompat::SPICEDefault);
    a_writingSubcircuit = true;
    startNetlist(stream, dialect);
    a_writingSubcircuit = false;
    for (const QString& line : std::as_const(joins)) stream << line;
    stream<<".ENDS\n";
    // Its own .model cards (Document Settings > Library) at the top level of
    // the netlist, not inside it: after its .ENDS, where the subcircuits are
    // defined - of a circuit that places it, and of one that places a
    // library part made of it (its <Spice> section ends with them). Inside
    // it they were what a .MODEL block in it is.
    stream<<Schematic::modelCardsOf(a_schematic->getModelCards());
}

/*!
 * \brief AbstractSpiceKernel::getLabelledNets gets all of the named nets in the schematic,
 * where a named net is either a node or wire with a label.
 * \param dialect SpiceDialect whether or not this is for Xyce/NGSpice
 * \return QSet of named nets
 */
QSet<QString> AbstractSpiceKernel::getLabelledNets(spicecompat::SpiceDialect dialect)
{
    QSet<QString> namedNets;

    // iterate over all nodes and save labels
    for (Node *pn : a_schematic->a_DocNodes) {
        if (pn->hasLabel()) {
            namedNets.insert(pn->label()->Name);
        }
    }

    // iterate over all wires and save labels
    for (Wire *pw : a_schematic->a_DocWires) {
        if (pw->hasLabel()) {
            namedNets.insert(pw->label()->Name);
        }
    }

    // iterate over all probes
    for (Component *pc : a_schematic->a_DocComps) {
        if (pc->isProbe) {
            namedNets.insert(pc->getProbeVariable(dialect));
        }
    }

    return namedNets;
}

/*!
 * \brief AbstractSpiceKernel::getActiveLabelledNets gets all of the named nets that is connected to
 * an active or shorted component, in the schematic, where a named net is either a node or wire with a label.
 * \param dialect SpiceDialect whether or not this is for Xyce/NGSpice
 * \return QSet of named active nets
 */
QSet<QString> AbstractSpiceKernel::getActiveLabelledNets(spicecompat::SpiceDialect dialect)
{
    QSet<Wire*> visitedWires;
    QSet<QString> activeNets;

    // helper function to add all nodes and wires assosciated with a given node
    // iteratively traverses all the wires that is connected to startNode
    auto insertNodeLabels = [&visitedWires](QSet<QString> &set, Node *startNode) {
        if (!startNode) return;

        QStack<Node*> stack;
        stack.push(startNode);

        // collect label from starting node before traversal
        if (startNode->hasLabel()) set.insert(startNode->label()->Name);

        while (!stack.isEmpty()) {
            Node *pn = stack.pop();

            for (Wire *pw : pn->wires()) {
                if (visitedWires.contains(pw)) continue;
                visitedWires.insert(pw);

                // the label is attached to the wire itself
                if(pw->hasLabel()) set.insert(pw->label()->Name);

                // Port1/Port2 on a wire might be connected to a different wire,
                // push the far end of the wire onto the stack for further traversal
                Node *other = (pw->Port1 == pn) ? pw->Port2 : pw->Port1;
                if (other) {
                    if (other->hasLabel()) set.insert(other->label()->Name);
                    stack.push(other);
                }
            }
        }
    };

    for (Component *pc : a_schematic->a_DocComps) {
        // we need to add both COMP_IS_SHORTED and COMP_IS_ACTIVE
        // since COMP_IS_SHORTED adds (valid) resistors
        if (pc->isActive == COMP_IS_OPEN) continue;
        // we can't measure the actual probe unless active
        if (pc->isProbe && pc->isActive == COMP_IS_ACTIVE) {
            activeNets.insert(pc->getProbeVariable(dialect));
        }
        for (Port *pp : pc->Ports) {
            insertNodeLabels(activeNets, pp->Connection);
        }
    }

    return activeNets;
}

/*!
 * \brief AbstractSpiceKernel::getValidNets takes the intersection between
 * AbstractSpiceKernel::getNamedNets and abstractSpiceKernel::getActiveNets
 * whereas, the discarded set is then the difference.
 * \param dialect SpiceDialect whether or not this is for Xyce/NGSpice
 * \return QSet of named active and valid nets
 */
QSet<QString> AbstractSpiceKernel::getValidNets(spicecompat::SpiceDialect dialect)
{
    QSet<QString> allNets = getLabelledNets(dialect);
    QSet<QString> activeNets = getActiveLabelledNets(dialect);
    QSet<QString> discardedNets = allNets - activeNets;

    // log every discarded net for easier debug
    if (!discardedNets.empty()) {
        qDebug() << "Netlisting: filtering" << discardedNets.size() << "net(s) attached to disabled components.";
        for (const QString &name : discardedNets) {
            qDebug() << "    " << name;
        }
    }
    // intersection between all and activeNets
    QSet<QString> valid = allNets & activeNets;
    // A net named as ground is node 0, which has no vector: "print v(0)"
    // stopped the whole run ("no such vector 0"). 0, and gnd, which the
    // netlist writes as 0 - ngspice takes gnd in any case as ground (the
    // netlist is read in lower case); Xyce and SPICE OPUS only 0.
    // A label whose net the netlist names otherwise (another label of the
    // net, or ground: Schematic::unifyNamedNets) is no node to print.
    QSet<QString> nodes;
    for (Node* pn : a_schematic->a_DocNodes) nodes.insert(pn->Name);
    for (Node* pn : a_schematic->a_DocNodes)
        if (pn->hasLabel() && !nodes.contains(pn->label()->Name)) valid.remove(pn->label()->Name);
    for (Wire* pw : a_schematic->a_DocWires)
        if (pw->hasLabel() && !nodes.contains(pw->label()->Name)) valid.remove(pw->label()->Name);
    const bool anyCase = dialect == spicecompat::SPICEDefault && QucsSettings.DefaultSimulator == spicecompat::simNgspice;
    for (auto it = valid.begin(); it != valid.end();) {
        const bool ground = spicecompat::normalize_node_name(*it) == QLatin1String("0")
                         || (anyCase && it->compare(QLatin1String("gnd"), Qt::CaseInsensitive) == 0);
        if (ground) it = valid.erase(it);
        else ++it;
    }
    return valid;
}

/*!
 * \brief AbstractSpiceKernel::slotSimulate Executes simulator
 */
void AbstractSpiceKernel::slotSimulate()
{

}



/*!
 * \brief AbstractSpiceKernel::parseNgSpiceSimOutput This method parses text raw spice
 *        output. Extracts a simulation points array and variables names and types (Real
 *        or Complex) from output.
 * \param ngspice_file Spice output file name
 * \param sim_points 2D array in which simulation points should be extracted
 * \param var_list This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 * \param isComplex Type of variables. True if complex. False if real.
 */
void AbstractSpiceKernel::parseNgSpiceSimOutput(QString ngspice_file, QList< QList<double> > &sim_points,
                                                QStringList &var_list, bool &isComplex,
                                                QStringList &extra_vars, QList<int> &extra_vars_dims)
{
    isComplex = false;
    bool isBinary = false;
    int NumPoints = 0;
    int bin_offset = 0;
    QByteArray content;

    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        //QTextStream ts(&ofile);
        content = ofile.readAll();
        ofile.close();
    }

    QTextStream ngsp_data(&content);
    sim_points.clear();
    bool start_values_sec = false;
    int NumVars=0; // Number of dep. and indep.variables
    while (!ngsp_data.atEnd()) { // Parse header;
        QRegularExpression sep("[ \t,]");
        QString lin = ngsp_data.readLine();
        if (lin.isEmpty()) continue;
        if (lin.contains("Flags")&&lin.contains("complex")) { // output consists of
            isComplex = true; // complex numbers
            continue;         // maybe ac_analysis
        }
        if (lin.contains("No. Variables")) {  // get number of variables
            NumVars=lin.section(sep,2,2,QString::SectionSkipEmpty).toInt();
            continue;
        }
        if (lin.contains("No. Points:")) {  // get number of variables
            NumPoints=lin.section(sep,2,2,QString::SectionSkipEmpty).toInt();
            continue;
        }
        if (lin=="Variables:") {
            readVariableNames(ngsp_data, NumVars, var_list, extra_vars, extra_vars_dims);
            continue;
        }
        if (lin=="Values:") {
            start_values_sec = true;
            continue;
        }
        if (lin=="Binary:") {
            isBinary = true;
            bin_offset = ngsp_data.pos();
        }

        if (isBinary) {
            QDataStream dbl(content);
            dbl.setByteOrder(QDataStream::LittleEndian);
            dbl.device()->seek(bin_offset);
            extractBinSamples(dbl, sim_points, NumPoints, NumVars, isComplex);
            break;
        }

        if (start_values_sec) {
            extractASCIISamples(lin,ngsp_data,sim_points,NumVars,isComplex);
        }
    }
}


/*!
 * \brief AbstractSpiceKernel::parseHBOutput Parse Xyce Harmonic balance (HB) simulation output.
 * \param ngspice_file Spice output file name
 * \param sim_points 2D array in which simulation points should be extracted
 * \param var_list This list is filled by simulation variables. There is a list of dependent
 *        variables. Independent hbfrequency variable is always the first in this list.
 * \param hasParSweep[out] Set to true if dataset contains parameter sweep output.
 */
void AbstractSpiceKernel::parseHBOutput(QString ngspice_file, QList<QList<double> > &sim_points,
                                        QStringList &var_list, bool &hasParSweep)
{
    var_list.clear();
    sim_points.clear();
    hasParSweep = false;
    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream hb_data(&ofile);
        var_list.append("hbfrequency");
        while (!hb_data.atEnd()) {
            QString lin = hb_data.readLine();
            if (lin.isEmpty()) continue;
            if (lin.contains("Parameter Sweep")) {
                hasParSweep = true;
                continue;
            }
            if (lin.startsWith("Index")) { // CSV heading
                    QStringList vars1 = lin.split(" ",Qt::SkipEmptyParts);
                    vars1.removeFirst();
                    vars1.removeFirst();
                    QStringList norm_vars;
                    for (const QString& v : vars1) { // Normalize variables
                        QString nv = v;
                        nv.remove(0,3).chop(1); // extract variable between "Re|Im(" and ")"
                        if (!norm_vars.contains(nv))
                            norm_vars.append(nv);
                    }
                    var_list.append(norm_vars);
            }
            if ((lin.contains(QRegularExpression("\\d*\\.\\d+[+-]*[eE]*[\\d]*")))) { // CSV dataline
                QStringList vals = lin.split(" ",Qt::SkipEmptyParts);
                QList <double> sim_point;
                sim_point.clear();
                for (int i=1;i<vals.count();i++) {
                    sim_point.append(vals.at(i).toDouble());
                }
                sim_points.append(sim_point);
            }
        }
        ofile.close();
    }
}

/*!
 * \brief AbstractSpiceKernel::parseFourierOutput Parse output of fourier simulation.
 * \param ngspice_file[in] Spice output file name
 * \param sim_points[out] 2D array in which simulation points should be extracted
 * \param var_list[out] This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 */
void AbstractSpiceKernel::parseFourierOutput(QString ngspice_file, QList<QList<double> > &sim_points,
                                             QStringList &var_list)
{
    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {

        QTextStream ngsp_data(&ofile);
        QList<double> sim_point;
        int Nharm; // number of harmonics
        bool firstgroup = false;
        QRegularExpression sep("[ \t,]");
        QRegularExpression thd_rx("(?<=THD:).*(?=%)");
        sim_points.clear();
        var_list.clear();

        if ( a_parseFourTHD ) {
            var_list.append("");
            sim_point.append(0.0);
        } else
            var_list.append("fourierfreq");

        while (!ngsp_data.atEnd()) {
            QString lin = ngsp_data.readLine();
            if (lin.isEmpty()) continue;
            if (lin.contains("Fourier analysis for")) {
                QStringList tokens = lin.split(sep,Qt::SkipEmptyParts);
                QString var; // TODO chech
                for (const QString& var1 : tokens) {
                    if (var1.contains('(')&&var1.contains(')')) {
                        var = var1;
                        break;
                    }
                }

                if (var.endsWith(':')) var.chop(1);
                if ( a_parseFourTHD )
                    var_list.append("thd_%("+var+")");
                else {
                    var_list.append("magnitude("+var+")");
                    var_list.append("phase("+var+")");
                    var_list.append("norm(mag("+var+"))");
                    var_list.append("norm(phase("+var+"))");
                }
                continue;
            }
            if (lin.contains("No. Harmonics:")) {
                if ( a_parseFourTHD ) {
                    sim_point.append(thd_rx.match(lin).captured(0).toDouble());
                    continue;
                }
                QString ss = lin.section(sep,2,2,QString::SectionSkipEmpty);
                if (ss.endsWith(',')) ss.chop(1);
                Nharm = ss.toInt();
                // Skip to the table header; a file cut off before it must
                // not spin on readLine() at the end of the stream.
                while (!ngsp_data.atEnd() && !ngsp_data.readLine().contains(QRegularExpression("Harmonic\\s+Frequency")));
                if (QucsSettings.DefaultSimulator != spicecompat::simXyce) lin = ngsp_data.readLine(); // dummy line
                for (int i=0;i<Nharm && !ngsp_data.atEnd();i++) {
                    if (firstgroup && i >= sim_points.count()) break;   // more harmonics than the first group had
                    lin = ngsp_data.readLine();
                    if (!firstgroup) {
                        sim_point.clear();
                        sim_point.append(lin.section(sep,1,1,QString::SectionSkipEmpty).toDouble()); // freq
                        sim_point.append(lin.section(sep,2,2,QString::SectionSkipEmpty).toDouble()); // magnitude
                        sim_point.append(lin.section(sep,3,3,QString::SectionSkipEmpty).toDouble()); // phase
                        sim_point.append(lin.section(sep,4,4,QString::SectionSkipEmpty).toDouble()); // normalized magnitude
                        sim_point.append(lin.section(sep,5,5,QString::SectionSkipEmpty).toDouble()); // normalized phase
                        sim_points.append(sim_point);
                    } else {
                        sim_points[i].append(lin.section(sep,2,2,QString::SectionSkipEmpty).toDouble()); // magnitude
                        sim_points[i].append(lin.section(sep,3,3,QString::SectionSkipEmpty).toDouble()); // phase
                        sim_points[i].append(lin.section(sep,4,4,QString::SectionSkipEmpty).toDouble()); // normalized magnitude
                        sim_points[i].append(lin.section(sep,5,5,QString::SectionSkipEmpty).toDouble()); // normalized phase
                    }
                }
                firstgroup = true;
            }
        }
        if ( a_parseFourTHD )
            sim_points.append(sim_point);
        a_parseFourTHD = !a_parseFourTHD;
        ofile.close();
    }
}

/*!
 * \brief AbstractSpiceKernel::parseNoiseOutput Parse output of .NOISE simulation.
 * \param[in] ngspice_file Spice output file name
 * \param[out] sim_points 2D array in which simulation points should be extracted. All simulation
 *        points from all sweep variable steps are extracted in a single array
 * \param[out] var_list This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 * \param[out] ParSwp Set to true if there was parameter sweep
 */
void AbstractSpiceKernel::parseNoiseOutput(QString ngspice_file, QList<QList<double> > &sim_points,
                                           QStringList &var_list, bool &ParSwp)
{
    var_list.clear();
    var_list.append(""); // dummy indep var
    var_list.append("inoise_total");
    var_list.append("onoise_total");

    ParSwp = false;
    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ngsp_data(&ofile);
        sim_points.clear();
        int cnt = 0;
        while (!ngsp_data.atEnd()) {
            QString line = ngsp_data.readLine();
            if (line.contains('=')) {
                QList <double> sim_point;
                sim_point.append(0.0);
                sim_point.append(line.section('=',1,1).toDouble());
                line = ngsp_data.readLine();
                sim_point.append(line.section('=',1,1).toDouble());
                sim_points.append(sim_point);
                cnt++;
            }
        }
        if (cnt>1) ParSwp = true;
        ofile.close();
    }
}

void AbstractSpiceKernel::parsePZOutput(QString ngspice_file, QList<QList<double> > &sim_points,
                                        QStringList &var_list, bool &ParSwp)
{
    //static bool zeros = false; // first run --- poles; second run --- zeros
                        // because poles and zeros vectors have unequal dimension
    QString var;
    if (a_parsePZzeros) var = "zero";
    else var = "pole";

    var_list.clear();
    sim_points.clear();
    ParSwp = false;
    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ngsp_data(&ofile);
        QStringList lines = ngsp_data.readAll().split("\n");

        if (lines.count("PZ analysis")>1) ParSwp = true;

        for (const QString& lin : lines) {  // Extract poles
            if (lin.contains(var + "(")) {
                if (!var_list.contains(var)) {
                    var_list.append(var+"_number");
                    var_list.append(var);
                }
                QList <double> sim_point;
                sim_point.append(lin.section('(',1,1).section(')',0,0).toDouble());
                QString right = lin.section("=",1,1);
                sim_point.append(right.section(",",0,0).toDouble());
                sim_point.append(right.section(",",1,1).toDouble());
                sim_points.append(sim_point);
            }
        }
        a_parsePZzeros = !a_parsePZzeros;
        ofile.close();
    }
}

/*!
 * \brief AbstractSpiceKernel::parseSENSOutput Parse output after DC sensitivity analysis.
 * \param[in] ngspice_file Spice output file name
 * \param[out] sim_points 2D array in which simulation points should be extracted. All simulation
 *        points from all sweep variable steps are extracted in a single array
 * \param[out] var_list This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 */
void AbstractSpiceKernel::parseSENSOutput(QString ngspice_file, QList<QList<double> > &sim_points,
                                          QStringList &var_list)
{
    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ngsp_data(&ofile);
        QStringList lines = ngsp_data.readAll().split("\n");
        // Extract variables
        int cnt = 0;
        for (auto lin=lines.begin(); lin != lines.end(); lin++) {
            if (lin->contains("Sens analysis")) cnt++;
            if ( lin->contains('=')) {
                QString var = (*lin).section("=",0,0).trimmed();
                var_list.append(var);
            }
            if (cnt>=2) break;
        }

        // Extract values
        QList <double> sim_point;
        cnt = 0;
        for (auto lin=lines.begin(); lin != lines.end(); lin++) {
            if (lin->contains('=')) {
                double val = (*lin).section("=",1,1).trimmed().toDouble();
                sim_point.append(val);
                cnt++;
            }
            if (cnt >= var_list.count()) {
                sim_points.append(sim_point);
                sim_point.clear();
                cnt = 0;
            }
        }
        ofile.close();
    }
}

/*!
 * \brief AbstractSpiceKernel::parseDC_OPoutput Parse DC OP simulation result and setup
 *        schematic node names to show DC bias
 * \param ngspice_file[in] DC OP results test file
 */
void AbstractSpiceKernel::parseDC_OPoutput(QString ngspice_file)
{
    QHash<QString,double> NodeVals;
    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ngsp_data(&ofile);
        QStringList lines = ngsp_data.readAll().split("\n");
        for (const QString& lin : lines) {
            if (lin.contains('=')) {
                QString nod = lin.section('=',0,0).remove(' ');
                double val = lin.section('=',1,1).toDouble();
                NodeVals.insert(nod,val);
            }
        }
        ofile.close();
    }

    // Update Node labels on schematic
    SweepDialog *swpdlg = new SweepDialog(a_schematic,&NodeVals);
    delete swpdlg;

    // The operating point of every device, from ngspice's "show all" -
    // written after the node values by the same run: an older file is a
    // previous run's (the Scratch folder keeps them).
    QList<qucs_s::oppoint::Device> devices;
    const QFileInfo nodes(ngspice_file), shown(ngspice_file + "_dev");
    if (shown.exists() && shown.lastModified() >= nodes.lastModified()) {
        QFile f(shown.filePath());
        if (f.open(QIODevice::ReadOnly))
            devices = qucs_s::oppoint::parseShow(QString::fromUtf8(f.readAll()));
    }
    QStringList components;
    for (Component *c : a_schematic->a_DocComps) components << c->Name;
    qucs_s::oppoint::attribute(devices, components);
    a_schematic->setOperatingPoint(devices);

    a_schematic->setShowBias(1);
}

/*!
 * \brief AbstractSpiceKernel::parseDC_OPoutputXY Parse DC OP simulation result for XYCE
 *        and setup schematic node names to show DC bias
 * \param ngspice_file[in] DC OP results test file
 */
void AbstractSpiceKernel::parseDC_OPoutputXY(QString xyce_file)
{
    QHash<QString,double> NodeVals;
    QFile ofile(xyce_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ngsp_data(&ofile);
        QStringList lines = ngsp_data.readAll().split("\n");
        if (lines.count()>=2) {
            QStringList nods = lines.at(0).split(QRegularExpression("\\s"), Qt::SkipEmptyParts);
            QStringList vals = lines.at(1).split(QRegularExpression("\\s"), Qt::SkipEmptyParts);
            QStringList::iterator n,v;
            for(n = nods.begin(),v = vals.begin();n!=nods.end()&&v!=vals.end();n++,v++) {
                if ((*n).startsWith("I(")) {
                    (*n).remove(0,2).chop(1);
                    (*n) += "#branch";  // Ngspice compatible
                } else (*n).remove(0,2).chop(1); // Remove (I|V), starting ( and closing )
                NodeVals.insert((*n).toLower(),(*v).toDouble());
            }
        }
        ofile.close();
    }

    // Update Node labels on schematic
    SweepDialog *swpdlg = new SweepDialog(a_schematic,&NodeVals);
    delete swpdlg;

    a_schematic->setOperatingPoint({});   // Xyce has no "show all"
    a_schematic->setShowBias(1);
}

/*!
 * \brief AbstractSpiceKernel::parseSTEPOutput This method parses text raw spice
 *        output from Parameter sweep analysis. Can parse data that uses appedwrite.
 *        Extracts a simulation points array and variables names and types (Real
 *        or Complex) from output.
 * \param ngspice_file Spice output file name
 * \param sim_points 2D array in which simulation points should be extracted. All simulation
 *        points from all sweep variable steps are extracted in a single array
 * \param var_list This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 * \param isComplex Type of variables. True if complex. False if real.
 */
void AbstractSpiceKernel::parseSTEPOutput(QString ngspice_file,
                     QList< QList<double> > &sim_points,
                     QStringList &var_list, bool &isComplex,
                     QStringList &extra_vars, QList<int> &extra_vars_dims)
{
    isComplex = false;
    bool isBinary = false;
    int bin_offset = 0;
    QByteArray content;

    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        content = ofile.readAll();
        ofile.close();
    }

    QTextStream ngsp_data(&content);
    sim_points.clear();
    bool start_values_sec = false;
    bool header_parsed = false;
    int NumVars=0; // Number of dep. and indep.variables
    int NumPoints=0; // Number of simulation points
    while (!ngsp_data.atEnd()) {
        QRegularExpression sep("[ \t,]");
        QString lin = ngsp_data.readLine();
        if (lin.isEmpty()) continue;
        if (lin.contains("Plotname:")&&  // skip operating point
            (lin.contains("DC operating point"))) {
            // ...up to the next plot; readLine() at the end of the file
            // returns an empty string forever, so stop there too.
            for(bool t = false; !t && !ngsp_data.atEnd(); t = (ngsp_data.readLine().startsWith("Plotname:")));
        }
        if (!header_parsed) {
            if (lin.contains("Flags")&&lin.contains("complex")) { // output consists of
                isComplex = true; // complex numbers
                continue;         // maybe ac_analysis
            }
            if (lin.contains("No. Variables")) {  // get number of variables
                NumVars=lin.section(sep,2,2,QString::SectionSkipEmpty).toInt();
                continue;
            }
            if (lin.contains("No. Points:")) {  // get number of variables
                NumPoints=lin.section(sep,2,2,QString::SectionSkipEmpty).toInt();
                continue;
            }
            if (lin=="Variables:") {
                readVariableNames(ngsp_data, NumVars, var_list, extra_vars, extra_vars_dims);
                header_parsed = true;
                continue;
            }
        }

        if (lin=="Values:") {
            start_values_sec = true;
            continue;
        }
        if (lin=="Binary:") {
            isBinary = true;
            bin_offset = ngsp_data.pos();
        }

        if (isBinary) {
            QDataStream dbl(content);
            dbl.setByteOrder(QDataStream::LittleEndian);
            dbl.device()->seek(bin_offset);
            extractBinSamples(dbl,sim_points,NumPoints,NumVars,isComplex);
            int pos = dbl.device()->pos();
            ngsp_data.seek(pos);
            isBinary = false;
            continue;
        }


        if (start_values_sec) {
            if (!extractASCIISamples(lin,ngsp_data,sim_points,NumVars,isComplex)) continue;
        }

    }
}

/*!
 * \brief AbstractSpiceKernel::parsePrnOutput Parse scalar print output.
 * \param[in] ngspice_file Spice output file name
 * \param[out] sim_points 2D array in which simulation points should be extracted. All simulation
 *        points from all sweep variable steps are extracted in a single array
 * \param[out] var_list This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 */
void AbstractSpiceKernel::parsePrnOutput(const QString &ngspice_file,
                                         QList<QList<double> > &sim_points,
                                         QStringList &var_list,
                                         bool isComplex) {
    QChar eq_sep = '=';
    QChar reim_sep = ',';
    QList <double> sim_point;

    QFile ofile(ngspice_file);
    if (ofile.open(QFile::ReadOnly)) {
        var_list.clear();
        sim_points.clear();
        var_list.append("");  // dummy indep var
        sim_point.append(0.0);
        QTextStream data(&ofile);
        while (!data.atEnd()) {
            QString line = data.readLine();
            if (line.contains(eq_sep)) {
                QString var = line.section(eq_sep, 0, 0).trimmed();
                if (!var.startsWith('_')) {
                    QString val = line.section(eq_sep, 1, 1).trimmed();
                    double re = val.section(reim_sep, 0, 0).toDouble();
                    double im = val.section(reim_sep, 1, 1).toDouble();
                    var_list.append(var);
                    sim_point.append(re);
                    if ( isComplex )
                        sim_point.append(im);
                }
            }
        }
        sim_points.append(sim_point);
        ofile.close();
    }
}

/*!
 * \brief AbstractSpiceKernel::readVariableNames Read the "Variables:" block
 *        of a raw file: one line "<index> <name> <type> [dims=...]" per
 *        variable. The block ends where the file does, whatever "No.
 *        Variables" claimed; NumVars is set to the number actually read, so
 *        that every sample row and the name list agree.
 */
void AbstractSpiceKernel::readVariableNames(QTextStream &ngsp_data, int &NumVars, QStringList &var_list,
                                            QStringList &extra_vars, QList<int> &extra_vars_dims)
{
    const QRegularExpression sep("[ \t,]");
    var_list.clear();
    for (int i = 0; i < NumVars && !ngsp_data.atEnd(); i++) {
        const QString lin = ngsp_data.readLine();
        const QString var = lin.section(sep, 1, 1, QString::SectionSkipEmpty);
        var_list.append(var);
        if (i > 0 && lin.contains("dims=")) {
            extra_vars.append(var); // XSPICE digital node or scalar
            QString tail = lin.section("dims=", 1, 1, QString::SectionSkipEmpty);
            extra_vars_dims.append(tail.toInt());
        }
    }
    NumVars = var_list.count();
}

/*!
 * \brief AbstractSpiceKernel::extractBinSamples Read NumPoints rows of
 *        NumVars doubles (twice that for complex data) from the binary
 *        section. A file that ends early yields only its complete rows.
 */
void AbstractSpiceKernel::extractBinSamples(QDataStream &dbl, QList<QList<double> > &sim_points,
                                            int NumPoints, int NumVars, bool isComplex)
{
    if (NumVars < 1) return;
    const qint64 bytesPerPoint = qint64(NumVars) * (isComplex ? 2 : 1) * qint64(sizeof(double));
    const qint64 available = dbl.device()->size() - dbl.device()->pos();
    if (available < bytesPerPoint) return;
    int cnt = qMin(qint64(NumPoints), available / bytesPerPoint);
    while (cnt>0) {
        QList<double> sim_point;
        sim_point.reserve(1 + (NumVars - 1) * (isComplex ? 2 : 1));
        double re,im;
        dbl>>re; // Indep. variable
        sim_point.append(re);
        if (isComplex) dbl>>im; // drop Im part of indep.var
        for (int i=1;i<NumVars;i++) { // first variable is independent
            if (isComplex) {
                dbl>>re; // Re
                dbl>>im; // Im
                sim_point.append(re);
                sim_point.append(im);
            } else {
                dbl>>re;
                sim_point.append(re); // Re
            }
        }
        if (dbl.status() != QDataStream::Ok) break;   // short read: drop the row
        sim_points.append(sim_point);
        cnt--;
    }
}

bool AbstractSpiceKernel::extractASCIISamples(QString &lin, QTextStream &ngsp_data,
                                              QList<QList<double> > &sim_points, int NumVars, bool isComplex)
{
    QRegularExpression sep("[ \t,]");
    QList<double> sim_point;
    bool ok = false;
    QRegularExpression dataline_patter("^ *[0-9]+[ \t]+.*");
    if (!dataline_patter.match(lin).hasMatch()) return false;
    double indep_val = lin.section(sep,1,1,QString::SectionSkipEmpty).toDouble(&ok);
    //double indep_val = lin.split(sep,QString::SkipEmptyParts).at(1).toDouble(&ok); // only real indep vars
    if (!ok) return false;
    sim_point.append(indep_val);
    // Only a complete row is kept: the conversion indexes every row by the
    // number of variables.
    for (int i=0;i<NumVars;i++) {
        if (ngsp_data.atEnd()) return false;
        if (isComplex) {
            QStringList lst = ngsp_data.readLine().split(sep, Qt::SkipEmptyParts);
            if (lst.count()!=2) return false;
            double re_dep_val = lst.at(0).toDouble();  // for complex sim results
            double im_dep_val = lst.at(1).toDouble();  // imaginary part follows
            sim_point.append(re_dep_val);              // real part
            sim_point.append(im_dep_val);
        } else {
            double dep_val = ngsp_data.readLine().remove(sep).toDouble();
            sim_point.append(dep_val);
        }
    }
    sim_points.append(sim_point);
    return true;
}

/*!
 * \brief AbstractSpiceKernel::parseXYCESTDOutput
 * \param std_file[in] XYCE STD output file name
 * \param sim_points[out] 2D array in which simulation points should be extracted
 * \param var_list[out] This list is filled by simulation variables. There is a list of dependent
 *        and independent variables. An independent variable is the first in list.
 * \param isComplex[out] Type of variables. True if complex. False if real.
 */
void AbstractSpiceKernel::parseXYCESTDOutput(QString std_file, QList<QList<double> > &sim_points,
                                             QStringList &var_list, bool &isComplex, bool &hasParSweep)
{
    isComplex = false;
    QString content;

    QFile ofile(std_file);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ts(&ofile);
        content = ts.readAll();
        ofile.close();
    }

    QTextStream ngsp_data(&content);
    sim_points.clear();
    var_list.clear();
    QStringList complex_var_list;
    QList<int> complex_var_idx;
    while (!ngsp_data.atEnd()) { // Parse header;
        QString lin = ngsp_data.readLine();
        if (lin.isEmpty()) continue;
        if (lin.contains("Parameter Sweep")) {
            hasParSweep = true;
            continue;
        }
        if (lin.startsWith("End of ")) continue;
        if (lin.startsWith("Index ",Qt::CaseInsensitive)) {
            var_list = lin.split(" ", Qt::SkipEmptyParts);
            var_list.removeFirst(); // Drop Index
            for(int i = 0; i < var_list.count()-1; i++) {
                QString var_re = var_list.at(i);
                QString var_im = var_list.at(i+1);
                if (var_re.startsWith("Re(") &&
                    var_im.startsWith("Im(")) {
                    QString var = var_re;
                    var.remove(0,3);
                    var.chop(1);
                    complex_var_list.append(var);
                    complex_var_idx.append(i+1);
                    isComplex = true;
                }
            }
            continue;
        } else {
            QStringList val_lst = lin.split(" ", Qt::SkipEmptyParts);
            if (val_lst.count() < var_list.count() + 1) continue;   // short or non-data line
            QList<double> sim_point;
            for (int i = 1; i <= var_list.count(); i++ ) {
                if (isComplex && i != 1) {
                    sim_point.append(val_lst.at(i).toDouble()); // Re and Im
                    sim_point.append(0.0);                      // real vars
                } else {
                    sim_point.append(val_lst.at(i).toDouble());
                }
            }
            if (isComplex) { // reassemble complex variables
                for (int j = 0; j < complex_var_list.count(); j++) {
                    int idx = complex_var_idx[j];
                    sim_point.append(val_lst.at(idx).toDouble());
                    sim_point.append(val_lst.at(idx+1).toDouble());
                }
            }
            //sim_point.removeFirst(); // Index
            sim_points.append(sim_point);
        }
    }
    if (isComplex) {
        var_list.append(complex_var_list);
    }
}


/*!
 * \brief AbstractSpiceKernel::parseXYCENoiseLog
 * \param logfile
 * \param sim_points
 * \param var_list
 */
void AbstractSpiceKernel::parseXYCENoiseLog(QString logfile, QList<QList<double> > &sim_points,
                                            QStringList &var_list)
{
    var_list.clear();
    var_list.append(""); // dummy indep var
    var_list.append("ONOISE_TOTAL");
    var_list.append("INOISE_TOTAL");
    QString content;
    QList <double> sim_point;
    sim_point.append(0.0);

    QFile ofile(logfile);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ts(&ofile);
        content = ts.readAll();
        ofile.close();
    }

    QTextStream data(&content);
    sim_points.clear();
    while (!data.atEnd()) { // Parse header;
        QString lin = data.readLine();
        if (lin.startsWith("Total Output Noise")) {
            double val = lin.section('=',1,1).toDouble();
            sim_point.append(val);
        }
        if (lin.startsWith("Total Input Noise")) {
            double val = lin.section('=',1,1).toDouble();
            sim_point.append(val);
        }
    }
    sim_points.append(sim_point);
}

/*!
 * \brief AbstractSpiceKernel::parseResFile Extract sweep variable name and
 *        values from Ngspice or Xyce *.res output
 * \param resfile A name of a *.res file
 * \param var QString in which war is stored
 * \param values String list in which values are extracted
 */
void AbstractSpiceKernel::parseResFile(QString resfile, QString &var, QStringList &values)
{
    var.clear();
    values.clear();

    QFile ofile(resfile);
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream swp_data(&ofile);
        QRegularExpression point_pattern("^\\s*[0-9]+ .*");
        QRegularExpression var_pattern("^STEP\\s+.*");
        QRegularExpression sep("\\s");
        while (!swp_data.atEnd()) {
            QString lin = swp_data.readLine();
            if (var_pattern.match(lin).hasMatch()) {
                var = lin.split(sep, Qt::SkipEmptyParts).last();
            }
            if (point_pattern.match(lin).hasMatch()) {
                values.append(lin.split(sep, Qt::SkipEmptyParts).last());
            }
        }
        ofile.close();
    }
}

/*!
 * \brief AbstractSpiceKernel::checkRawOutupt Determine Ngspice Raw output contains
 *        parameter sweep or is XYCE STD output.
 * \param ngspice_file[in] Raw output file name
 * \param values[out] Numbers of parameter sweep steps
 * \return true if parameter sweep presents, false otherwise
 */
int AbstractSpiceKernel::checkRawOutupt(QString ngspice_file, QStringList &values)
{
    values.clear();

    QFile ofile(ngspice_file);
    int plots_cnt = 0;
    int zeroindex_cnt = 0;
    int prnln_cnt = 0;
    bool isXyce = false;
    if (ofile.open(QFile::ReadOnly)) {
        QTextStream ngsp_data(&ofile);
        QRegularExpression prnln_rx("^[A-Za-z].*\\s=\\s-?\\d.\\d+[Ee][+-]\\d+");
        QRegularExpression rx("^0\\s+[0-9].*"); // Zero index pattern
        while (!ngsp_data.atEnd()) {
            QString lin = ngsp_data.readLine();
            if (lin.startsWith("Plotname: ")) {
                plots_cnt++;
                values.append(QString::number(plots_cnt));
            }
            if (lin.startsWith("End of Xyce(TM)")) isXyce = true;
            if (rx.match(lin).hasMatch()) {
                zeroindex_cnt++;
                values.append(QString::number(zeroindex_cnt));
            }
            if (prnln_rx.match(lin).hasMatch())
                prnln_cnt++;
        }
        ofile.close();
    }
    int filetype = Unknown;
    if (plots_cnt>1) filetype = spiceRawSwp;
    else if ((plots_cnt == 0)&&(isXyce)){
        if (zeroindex_cnt>1) filetype = xyceSTDswp;
        else filetype = xyceSTD;
    } else filetype = spiceRaw;
    if ( (plots_cnt == 0) && (zeroindex_cnt == 0) && (prnln_cnt > 0) )
        filetype = spicePrn;
    return filetype;
}

/*!
 * \brief AbstractSpiceKernel::convertToQucsData Put data extracted from spice raw
 *        text output files (given in outputs_files property) into single XML
 *        Qucs Dataset.
 * \param qucs_dataset A file name of Qucs Dataset to create
 * \param xyce True if Xyce simulator was used.
 */
QString AbstractSpiceKernel::convertToQucsData(const QString &qucs_dataset)
{
    a_wroteNoResults = false;
    if (a_DC_OP_only) { // Don't touch existing datasets when only DC was simulated
        // It's need to show DC bias on schematic only
        for (const QString& outputfile : a_output_files) {
            QString full_outfile = a_workdir+QDir::separator()+outputfile;
            if (outputfile.endsWith(".dc_op")) {
                parseDC_OPoutput(full_outfile);
            } else if (outputfile.endsWith(".dc_op_xyce")) {
                parseDC_OPoutputXY(full_outfile); }
        }
        return {};
    }

    // Merge all outputs in a single Qucs dataset otherwise - written as it
    // is made, not held whole first: a 100,001-point transient of 252
    // vectors was a string of 900 MB. Into a file beside it, put in place
    // when it is whole (the one before stays when it fails, or is empty).
    if (QFileInfo(qucs_dataset).exists() && !QFileInfo(qucs_dataset).isWritable())
        return tr("Failed to create dataset file ") + QDir::toNativeSeparators(qucs_dataset) + ": " + tr("it is read-only") + "\n"
               + tr("Check write permission of the directory ") + QDir::toNativeSeparators(QFileInfo(qucs_dataset).path());
    // A folder that takes no new file, its dataset writable: into a
    // temporary file, copied over the dataset when it is whole. (Written in
    // place from the start, a run with no results left the dataset cut to
    // its first line.)
    QSaveFile beside(qucs_dataset);
    QTemporaryFile elsewhere;
    QFileDevice* dataset = &beside;
    if (!beside.open(QFile::WriteOnly)) {
        if (!QFileInfo(qucs_dataset).isFile() || !elsewhere.open())
            return tr("Failed to create dataset file ") + QDir::toNativeSeparators(qucs_dataset) + ": " + beside.errorString() + "\n"
                   + tr("Check write permission of the directory ") + QDir::toNativeSeparators(QFileInfo(qucs_dataset).path());
        dataset = &elsewhere;
    }
    // Text, or binary for a large run (datasetfile.h): the same blocks, the
    // values as doubles - smaller, every digit, and a block read alone.
    namespace df = qucs_s::datasetfile;
    std::unique_ptr<df::Writer> out;
    df::BinaryWriter* binary = nullptr;
    if (writesBinaryDataset()) {
        auto b = std::make_unique<df::BinaryWriter>(dataset);
        binary = b.get();
        out = std::move(b);
    } else {
        out = std::make_unique<df::TextWriter>(dataset);
    }
    QStringList taken;   // raw files taken whole into the binary dataset

    QString sim,indep;
    QStringList indep_vars;

    for (const QString& ngspice_output_filename : a_output_files) { // For every simulation convert results to Qucs dataset
        // NgMonteCarlo, NgCorners: results of their own shape (families
        // over the sample or the corner), under the component's name.
        if (qucs_s::ngstats::isResultFile(ngspice_output_filename)) {
            out->blocks(qucs_s::ngstats::datasetBlocks(a_workdir, ngspice_output_filename));
            continue;
        }
        // NgSweep: every point's waveforms as families, the recorded
        // values against the swept parameters.
        if (qucs_s::ngsweep::isResultFile(ngspice_output_filename)) {
            out->blocks(qucs_s::ngsweep::datasetBlocks(a_workdir, ngspice_output_filename, a_schematic));
            continue;
        }
        QList< QList<double> > sim_points;
        QStringList var_list, extra_vars;
        QString swp_var,swp_var2;
        QStringList swp_var_val,swp_var2_val;
        bool isComplex = false;
        bool hasParSweep = false;
        bool hasDblParSweep = false;
        QList<int> extra_vars_dims;

        QString dataset_prefix;
        bool isCustomPrefix = false;
        if ( ngspice_output_filename.startsWith("spice4qucs.") ) {
            dataset_prefix = ngspice_output_filename.section('.', 1, 1).toLower();
        } else {
            QRegularExpression dataset_prefix_rx("(?<=#).*?(?=#)");
            dataset_prefix = dataset_prefix_rx.match(ngspice_output_filename).captured(0).toLower();
            isCustomPrefix = !dataset_prefix.isEmpty();
        }
        QRegularExpression four_rx(".*\\.four[0-9]+$");
        QString full_outfile = a_workdir+QDir::separator()+ngspice_output_filename;
        if (ngspice_output_filename.endsWith("HB.FD.prn")) {
            //parseHBOutput(full_outfile,sim_points,var_list,hasParSweep);
            //isComplex = true;
            parseXYCESTDOutput(full_outfile,sim_points,var_list,isComplex,hasParSweep);
            if (hasParSweep) {
                QString res_file = QDir::toNativeSeparators(a_workdir + QDir::separator()
                                                        + "spice4qucs.hb.cir.res");
                parseResFile(res_file,swp_var,swp_var_val);
            }
        } else if (ngspice_output_filename.endsWith(".four") ||
                   four_rx.match(ngspice_output_filename).hasMatch()) {
            isComplex=false;
            parseFourierOutput(full_outfile,sim_points,var_list);
        } else if (ngspice_output_filename.endsWith(".ngspice.sens.dc.prn")) {
            isComplex = false;
            parseSENSOutput(full_outfile,sim_points,var_list);
        } else if (ngspice_output_filename.endsWith(".txt_std")) {
            parseXYCESTDOutput(full_outfile,sim_points,var_list,isComplex,hasParSweep);
        } else if (ngspice_output_filename.endsWith(".noise_log")) {
            isComplex = false;
            parseXYCENoiseLog(full_outfile,sim_points,var_list);
        } else if (ngspice_output_filename.endsWith(".noise")) {
            isComplex = false;
            parseNoiseOutput(full_outfile,sim_points,var_list,hasParSweep);
            if (hasParSweep) {
                QString res_file = QDir::toNativeSeparators(a_workdir + QDir::separator()
                                                        + "spice4qucs." + dataset_prefix + ".cir.res");
                parseResFile(res_file,swp_var,swp_var_val);
            }
        } else if (ngspice_output_filename.endsWith(".pz")) {
            isComplex = true;
            parsePZOutput(full_outfile,sim_points,var_list,hasParSweep);
            if (hasParSweep) {
                QString res_file = QDir::toNativeSeparators(a_workdir + QDir::separator()
                                                        + "spice4qucs." + dataset_prefix + ".cir.res");
                parseResFile(res_file,swp_var,swp_var_val);
            }
        } else if (ngspice_output_filename.endsWith(".SENS.prn")) {
            QStringList vals;
            int type = checkRawOutupt(full_outfile,vals);
            parseXYCESTDOutput(full_outfile,sim_points,var_list,isComplex,hasParSweep);
            if (type == xyceSTDswp) {
                hasParSweep = true;
                QString res_file = QDir::toNativeSeparators(a_workdir + QDir::separator()
                                                        + "spice4qucs.sens.cir.res");
                parseResFile(res_file,swp_var,swp_var_val);
            }
        } else if (ngspice_output_filename.endsWith("_swp.plot")) {
            hasParSweep = true;
            if (ngspice_output_filename.endsWith("_swp_swp.plot")) { // 2-var parameter sweep
                hasDblParSweep = true;
                QString res2_file = QDir::toNativeSeparators(a_workdir + QDir::separator()
                                                            + "spice4qucs." + dataset_prefix + ".cir.res1");
                parseResFile(res2_file,swp_var2,swp_var2_val);
            }

            QString res_file = QDir::toNativeSeparators(a_workdir + QDir::separator()
                                                    + "spice4qucs." + dataset_prefix + ".cir.res");
            parseResFile(res_file,swp_var,swp_var_val);

            parseSTEPOutput(full_outfile,sim_points,var_list,isComplex, extra_vars, extra_vars_dims);
        } else {
            // A plain binary raw file of a large run: block by block into
            // the binary dataset, not a value at a time through the rows.
            if (binary != nullptr && convertPlainRaw(full_outfile, dataset_prefix, isCustomPrefix, *binary)) {
                taken << full_outfile;
                continue;
            }
            int OutType = checkRawOutupt(full_outfile,swp_var_val);
            bool hasSwp = false;
            switch (OutType) {
            case spiceRawSwp:
                hasParSweep = true;
                swp_var = "Number";
                parseSTEPOutput(full_outfile,sim_points,var_list,isComplex, extra_vars, extra_vars_dims);
                break;
            case spiceRaw:
                parseNgSpiceSimOutput(full_outfile, sim_points, var_list, isComplex, extra_vars, extra_vars_dims);
                break;
            case xyceSTD:
                parseXYCESTDOutput(full_outfile,sim_points,var_list,isComplex,hasSwp);
                break;
            case xyceSTDswp:
                hasParSweep = true;
                swp_var = "Number";
                parseXYCESTDOutput(full_outfile,sim_points,var_list,isComplex,hasSwp);
                break;
            case spicePrn:
                isComplex = true;
                parsePrnOutput(full_outfile, sim_points, var_list, isComplex);
                break;
            default: break;
            }
        }
        if (var_list.isEmpty()) continue; // nothing to convert
        // Every row below is indexed by the number of variables; a parser
        // handed a damaged file can produce shorter ones. Drop those.
        {
            const qsizetype rowSize = isComplex ? 2 * var_list.count() - 1 : var_list.count();
            const qsizetype before = sim_points.count();
            sim_points.removeIf([rowSize](const QList<double>& row) { return row.count() < rowSize; });
            if (sim_points.count() != before)
                qWarning() << "convertToQucsData:" << (before - sim_points.count())
                           << "incomplete sample row(s) dropped from" << ngspice_output_filename;
        }
        normalizeVarsNames(var_list, dataset_prefix, isCustomPrefix);
        // prepend indep to extra_vars and extra_vars_dims
        extra_vars.prepend(var_list.first());
        extra_vars_dims.prepend(sim_points.count());
        normalizeVarsNames(extra_vars, dataset_prefix, isCustomPrefix);

        QString indep = var_list.first();
        //QList<double> sim_point;


        if (hasParSweep) {
            int indep_cnt;
            if (swp_var_val.isEmpty()) continue;
            if (hasDblParSweep&&swp_var2_val.isEmpty()) continue;
            if (hasDblParSweep) indep_cnt =  sim_points.count()/(swp_var_val.count()*swp_var2_val.count());
            else indep_cnt = sim_points.count()/swp_var_val.count();
            if (!indep.isEmpty()) {
                out->begin(QStringLiteral("indep %1 %2").arg(indep).arg(indep_cnt)); // output indep var: TODO: parameter sweep
                for (int i=0;i<indep_cnt;i++) {
                    out->real(sim_points.at(i).at(0));
                }
                out->end();
            }

            out->begin(QStringLiteral("indep %1 %2").arg(swp_var).arg(swp_var_val.count()));
            for (const QString& val : swp_var_val) {
                out->text(val.toUtf8());
            }
            out->end();
            if (indep.isEmpty()) indep = swp_var;
            else indep += " " + swp_var;
            if (hasDblParSweep) {
                out->begin(QStringLiteral("indep %1 %2").arg(swp_var2).arg(swp_var2_val.count()));
                for (const QString& val : swp_var2_val) {
                    out->text(val.toUtf8());
                }
                out->end();
                indep += " " + swp_var2;
            }
        } else if (!indep.isEmpty()) {
            out->begin(QStringLiteral("indep %1 %2").arg(indep).arg(sim_points.count())); // output indep var: TODO: parameter sweep
            for (auto& sim_point : sim_points) {
                out->real(sim_point.at(0));
            }
            out->end();
        }

        for(int i = 1 ; i < var_list.count(); i++) { // output dep var
            QString var = var_list.at(i);

            bool extra_indep = false; // For XSPICE digital vars or scalar
            bool is_scalar = false;
            // Find the correct index in extra_vars to get the dimension
            int current_extra_idx = extra_vars.indexOf(var);
            bool is_extra_var = (current_extra_idx != -1);
            // Get the extra_var length if any, otherwise fallback to sim_points
            int var_length = (is_extra_var && current_extra_idx < extra_vars_dims.count())
                  ? extra_vars_dims.at(current_extra_idx)
                  : sim_points.count();

            if (indep.isEmpty()) {
              out->begin(QStringLiteral("indep %1 %2").arg(var_list.at(i)).arg(sim_points.count()));
            } else {
              if (is_extra_var && !var.endsWith("_steps")) { // XSPICE digital node
                // requires another X-variable; not time
                QString var2 = var + "_steps";
                var2.remove("v(");
                var2.remove("i(");
                var2.remove(")");
                if (hasParSweep) {
                  var2 += " " + swp_var;
                  if (hasDblParSweep) var += " " + swp_var2;
                }
                if (var_list.contains(var2)) {
                  // it is digtial variable
                  out->begin(QStringLiteral("dep %1 %2").arg(var).arg(var2));
                } else {
                  // it is scalar
                  if (hasParSweep) {
                    out->begin(QStringLiteral("dep %1 %2").arg(var).arg(swp_var));
                  } else {
                    out->begin(QStringLiteral("indep %1 %2").arg(var).arg(var_length));
                    is_scalar = true;
                  }
                }
              } else if (is_extra_var && var.endsWith("_steps") && // indep XSPICE digital var
                         !var.contains("(") && !var.contains(")")) {
                extra_indep = true;
                out->begin(QStringLiteral("indep %1 %2").arg(var).arg(var_length));
              } else {
                out->begin(QStringLiteral("dep %1 %2").arg(var_list.at(i)).arg(indep));
              }
            }

            int count  = 0;
            for (int idx = 0; idx < sim_points.count(); idx++) {
                auto sim_point = sim_points.at(idx);
                if (is_extra_var) {
                  if (hasParSweep) {
                    if (count >= var_length) {
                      // forward variables with dim= suffix
                      int indep_cnt = sim_points.count()/swp_var_val.count();
                      idx = idx + (indep_cnt - var_length - 1);
                      count = 0;
                      if (idx < -1) break;   // inconsistent dims= in a damaged file
                      continue;
                    }
                  } else if (idx >= var_length){
                    break;
                  }
                }
                if (isComplex) {
                    out->complex(sim_point.at(2*(i-1)+1), sim_point.at(2*i));
                } else {
                    out->real(sim_point.at(i));
                }
                count++;
            }
            out->end();
        }
    }

    // The operating point of every device of an op analysis, from ngspice's
    // "show all" after it: with the node values the analysis printed, one
    // value each, named as ngspice names them (@jt1[id]).
    {
        QDir dir(a_workdir);
        for (const QString& shown : dir.entryList({QStringLiteral("*.op_dev")}, QDir::Files, QDir::Name)) {
            QFile f(dir.filePath(shown));
            if (!f.open(QIODevice::ReadOnly)) continue;
            for (const qucs_s::oppoint::Device& d : qucs_s::oppoint::parseShow(QString::fromUtf8(f.readAll())))
                for (const qucs_s::oppoint::Parameter& p : d.parameters)
                    if (qucs_s::oppoint::isOperatingQuantity(d, p.name) && std::isfinite(p.value)) {
                        out->begin(QStringLiteral("indep @%1[%2] 1").arg(d.name, p.name));
                        out->real(p.value);
                        out->end();
                    }
        }
    }

    // Results expected and none come: no dataset of nothing, which read as
    // a run that worked - the one before stays (stale: the run failed), and
    // why is told. (ngspice writes nothing for a write of more vectors
    // than it takes, and ends as if all went well.)
    if (!a_output_files.isEmpty() && out->empty()) {
        if (dataset == &beside) beside.cancelWriting();
        a_wroteNoResults = true;
        return tr("The simulator wrote no results: its output (%1) holds none. Look for an error in its log - "
                  "the dataset is the one from before.").arg(a_output_files.join(QStringLiteral(", ")));
    }
    if (QString why; !out->finish(&why)) {
        if (dataset == &beside) beside.cancelWriting();
        return tr("Failed to write dataset file ") + QDir::toNativeSeparators(qucs_dataset) + ": " + why;
    }

    // (Told by the caller: in a box, or in a tool's answer.)
    if (dataset == &beside) {
        if (!beside.commit())
            return tr("Failed to write dataset file ") + QDir::toNativeSeparators(qucs_dataset) + ": " + beside.errorString();
    } else {
        QFile over(qucs_dataset);
        if (!elsewhere.seek(0) || !over.open(QFile::WriteOnly | QFile::Truncate))
            return tr("Failed to write dataset file ") + QDir::toNativeSeparators(qucs_dataset) + ": " + over.errorString();
        while (!elsewhere.atEnd()) {
            const QByteArray part = elsewhere.read(1 << 20);
            if (part.isEmpty() || over.write(part) != part.size())
                return tr("Failed to write dataset file ") + QDir::toNativeSeparators(qucs_dataset) + ": " + over.errorString();
        }
    }
    // The raw simulator output stays in the Scratch folder (it is removed
    // before the next run of the same netlist), so it can be looked at from
    // the Content panel - but for a raw file taken whole into a binary
    // dataset, which has every value of it: not twice on the disk.
    for (const QString& raw : std::as_const(taken)) QFile::remove(raw);
    return {};
}

bool AbstractSpiceKernel::writesBinaryDataset() const
{
    if (a_datasetFormat != DatasetFormat::Settings) return a_datasetFormat == DatasetFormat::Binary;
    if (!QucsSettings.DatasetBinary) return false;
    // A script run after the simulation (Octave's) reads the dataset: text.
    if (a_schematic != nullptr
        && (a_schematic->getSimRunScript()
            || (a_schematic->getSimOpenDpl() && (a_schematic->getDataDisplay().endsWith(QLatin1String(".m"))
                                                 || a_schematic->getDataDisplay().endsWith(QLatin1String(".oct"))))))
        return false;
    qint64 bytes = 0;
    for (const QString& file : a_output_files) bytes += QFileInfo(QDir(a_workdir).filePath(file)).size();
    return bytes > qint64(QucsSettings.DatasetTextLimitMB) * 1024 * 1024;
}

// A plain binary raw file (one whole plot, no XSPICE digital node) as its
// blocks of a binary dataset: named as the rows' way names them, the values
// copied a few points at a time - none held whole, none written as text.
bool AbstractSpiceKernel::convertPlainRaw(const QString& rawPath, const QString& prefix, bool isCustomPrefix,
                                          qucs_s::datasetfile::BinaryWriter& out)
{
    namespace df = qucs_s::datasetfile;
    df::RawHeader header;
    if (!df::readRawHeader(rawPath, &header) || !df::isPlainBinaryRaw(header, QFileInfo(rawPath).size())) return false;
    QStringList names = header.variables;
    normalizeVarsNames(names, prefix, isCustomPrefix);
    const QString indep = names.first();
    if (indep.isEmpty()) return false;
    QList<qint64> offsets;
    offsets << out.reserve(QStringLiteral("indep %1 %2").arg(indep).arg(header.points), header.points, false);
    for (qsizetype i = 1; i < names.size(); ++i)
        offsets << out.reserve(QStringLiteral("dep %1 %2").arg(names.at(i), indep), header.points, header.complex);
    df::transposeRaw(rawPath, header, out, offsets);   // (a failure is the writer's, told by its finish())
    return true;
}

/*!
 * \brief AbstractSpiceKernel::removeAllSimulatorOutputs Clean temporary simulator
 *        datasets.
 */
void AbstractSpiceKernel::removeAllSimulatorOutputs()
{
    for (const QString& output_filename : a_output_files) {
        QString full_outfile = a_workdir+QDir::separator()+output_filename;
        QFile::remove(full_outfile);
    }
    QDir dir(a_workdir);
    // And the operating points of any earlier run - a DC bias run's, or an
    // op analysis's devices: what is read after this run must be its own.
    // (A DC bias run's files outlived every simulation after it, and told
    // of a circuit that was no more.)
    dir.setNameFilters(QStringList() << "*.cir.res*" << "*.dc_op" << "*.dc_op_dev" << "*.dc_op_xyce" << "*.op_dev");
    dir.setFilter(QDir::Files);
    foreach(QString file, dir.entryList())
        dir.remove(file);
    forgetOperatingPoint();
}

/*!
 * \brief AbstractSpiceKernel::forgetOperatingPoint A DC bias run's devices are
 *        its own or none: those of the run before, kept in the schematic,
 *        were read after a run that failed - which reads none - as if they
 *        were its (Claude's simulate listed them, the Operating Point tab
 *        showed them). Called as a DC bias run starts.
 */
void AbstractSpiceKernel::forgetOperatingPoint()
{
    if (a_DC_OP_only && a_schematic != nullptr) a_schematic->setOperatingPoint({});
}

/*!
 * \brief AbstractSpiceKernel::normalizeVarsNames Convert spice-style variable names to
 *        Qucs style and add simualation type prefix (i.e. AC, TRAN, DC). Conversion
 *        for harmonic balance variable and current probes variables are supported.
 * \param var_list This list contains variable names that need normalization.
 */
void AbstractSpiceKernel::normalizeVarsNames(QStringList &var_list, const QString &dataset_prefix, bool isCustom)
{
    QString prefix="";
    QString iprefix="";
    QString indep = var_list.first();
    bool HB = false;
    indep = indep.toLower();
    if (indep=="time") {
        prefix = "tran.";
        iprefix = "i(tran.";
    } else if (indep=="frequency") {
        prefix = "ac.";
        iprefix = "i(ac.";
    } else if (indep=="hbfrequency") {
        HB = true;
    }

    for(auto & it : var_list) { // For subcircuit nodes output i.e. v(X1:n1)
        it.replace(":","_");         // colon symbol is reserved in Qucs as dataset specifier
    }

    QStringList::iterator it=var_list.begin();

    QRegularExpression iprobe_pattern("^[Vv][Pp][Rr][0-9]+.*");
    QRegularExpression ivprobe_pattern("^[Vv][Pp][Rr][0-9]+.*");
    QRegularExpression ivprobe_pattern_ngspice("^(ac\\.|tran\\.)[Vv][Pp][Rr][0-9]+.*");
    // A device's vector that is a current (@r1[i], @q1[ic]): ngspice writes
    // it as i(@r1[i]) - an ngspice of one's own may keep its name. One
    // spelling, the one the netlist's write line and a probe give it: the
    // trace of a probed part (tran.@r1[i]) found no data under the other.
    static const QRegularExpression deviceCurrent(QStringLiteral("^[iI]\\((@[^()\\s]+)\\)$"));

    for (it++;it!=var_list.end();it++) {
        if (const QRegularExpressionMatch m = deviceCurrent.match(*it); m.hasMatch()) *it = m.captured(1);
        if ((!(it->startsWith(prefix)||it->startsWith(iprefix)))||(HB)) {
            if (HB) {
                QString suffix;
                if ((*it).startsWith('I')) suffix = ".Ib";
                else suffix = ".Vb";
                auto idx = it->indexOf('(');
                auto cnt = it->size();
                *it = it->right(cnt-idx-1);
                it->remove(')');
                *it += suffix;

                if (iprobe_pattern.match(*it).hasMatch()) (*it).remove(0,1);
            } else {
                *it = prefix + *it;
            }
        }
        QStringList lst = it->split('(');
        if (lst.count()>1) {

            if (ivprobe_pattern.match(lst.at(1)).hasMatch()) {
                lst[1].remove(0,1);
                *it = lst.join("(");
            } else if (ivprobe_pattern_ngspice.match(lst.at(1)).hasMatch()) {
                lst[1].replace(".v",".",Qt::CaseInsensitive);
                *it = lst.join("(");
            }
        }
    }

    if ( a_needsPrefix || isCustom || a_prefixedSims.contains(dataset_prefix) )
        if ( !dataset_prefix.isEmpty() ) {
            for ( it = var_list.begin() ; it != var_list.end() ; ++it)
                if ( !(*it).isEmpty() )
                    (*it).prepend(dataset_prefix + ".");
        }
}

/*!
 * \brief AbstractSpiceKernel::slotErrors Simulator errors handler
 * \param err
 */
void AbstractSpiceKernel::slotErrors(QProcess::ProcessError err)
{
    emit errors(err);
}

int AbstractSpiceKernel::exitCode() const
{
    if (a_simProcess->exitStatus() != QProcess::NormalExit || a_simProcess->error() == QProcess::FailedToStart)
        return -1;
    return a_simProcess->exitCode();
}

/*!
 * \brief AbstractSpiceKernel::slotFinished Simulation process normal finish handler
 */
void AbstractSpiceKernel::slotFinished()
{
    //a_output.clear();
    a_output += a_simProcess->readAllStandardOutput();
    emit finished();
    emit progress(100);
}

/*!
 * \brief AbstractSpiceKernel::slotProcessOutput Process a_simProcess output and report progress
 */
void AbstractSpiceKernel::slotProcessOutput()
{

}

/*!
 * \brief AbstractSpiceKernel::getOutput Get sdtout and stderr output of simulation
 *        process.
 * \return Simulation process output
 */
QString AbstractSpiceKernel::getOutput()
{
    return a_output;
}

QString AbstractSpiceKernel::processErrorString() const
{
    return a_simProcess->errorString();
}

/*!
 * \brief AbstractSpiceKernel::setSimulatorCmd Set simulator executable location
 * \param cmd Simulator executable absolute path. For example /usr/bin/ngspice
 */
void AbstractSpiceKernel::setSimulatorCmd(QString cmd)
{
    a_simulator_cmd = cmd;
}


/*!
 * \brief AbstractSpiceKernel::setSimulatorParameters Set simulator parameters
 * \param cmd Simulator executable absolute path. For example -plugin lib/Xyce_ADMS_Plugin.so
 */
void AbstractSpiceKernel::setSimulatorParameters(QString parameters)
{
    a_simulator_parameters = parameters;
}

/*!
 * \brief AbstractSpiceKernel::setWorkdir Set simulator working directory path
 *        to store netlist and temp data.
 * \param path[in] New working directory path
 */
void AbstractSpiceKernel::setWorkdir(QString path)
{
    a_workdir = path;
    QFileInfo inf(a_workdir);
    if (!inf.exists()) {
        QDir dir;
        dir.mkpath(a_workdir);
    }
}

/*!
 * \brief AbstractSpiceKernel::SaveNetlist Save netlist to file. Reimplemented
 *        in Ngspice and Xyce classes.
 */
void AbstractSpiceKernel::SaveNetlist(QString)
{

}

bool AbstractSpiceKernel::waitEndOfSimulation()
{
    return a_simProcess->waitForFinished(10000);
}

namespace {

void collectSpiceLibsIn(Schematic* sch, QSet<QString>& visited, QStringList& collected)
{
  for (Component *pc : sch->a_DocComps) {
    if (pc->Model == "Sub") {
      const QString file = ((Subcircuit *)pc)->getSubcircuitFile();
      if (!AbstractSpiceKernel::firstVisit(file, visited)) continue;
      Schematic sub(nullptr, file);
      if (!sub.loadDocument()) continue;   // load document if possible
      collectSpiceLibsIn(&sub, visited, collected);
    } else {
      QString libstr = pc->getSpiceLibrary();
      if (!collected.contains(libstr)) {
        collected.append(libstr);
      }
    }
  }
}

void collectVerilogAFilesIn(Schematic* sch, QSet<QString>& visited, QStringList& collected)
{
  for (Component *pc : sch->a_DocComps) {
    QStringList files;
    if (pc->Model == "Sub") {
      const QString file = ((Subcircuit *)pc)->getSubcircuitFile();
      if (!AbstractSpiceKernel::firstVisit(file, visited)) continue;
      Schematic sub(nullptr, file);
      if (!sub.loadDocument()) continue;
      collectVerilogAFilesIn(&sub, visited, collected);
      continue;
    }
    files = pc->getVerilogAFiles();
    for (const QString &f : std::as_const(files))
      if (!collected.contains(f)) collected.append(f);
  }
}

void collectSpiceLibraryFilesIn(Schematic* sch, QSet<QString>& visited, QStringList& collected)
{
  for (Component *pc : sch->a_DocComps) {
    QStringList new_libs;
    // A part left out of the circuit (open or shorted) needs none of its
    // files.
    if (pc->isActive != COMP_IS_ACTIVE) continue;
    if (pc->Model == "Sub") {
      const QString file = ((Subcircuit *)pc)->getSubcircuitFile();
      if (!AbstractSpiceKernel::firstVisit(file, visited)) continue;
      Schematic sub(nullptr, file);
      if (!sub.loadDocument()) continue;   // load document if possible
      collectSpiceLibraryFilesIn(&sub, visited, collected);
      continue;
    }
    new_libs = pc->getSpiceLibraryFiles();
    for (const auto& lib : new_libs) {
      if (!collected.contains(lib)) {
        collected.append(lib);
      }
    }
  }
}

} // namespace

bool AbstractSpiceKernel::firstVisit(const QString& file, QSet<QString>& visited)
{
  const QFileInfo info(file);
  const QString key = info.exists() ? info.canonicalFilePath() : info.absoluteFilePath();
  if (visited.contains(key)) return false;
  visited.insert(key);
  return true;
}

QSet<QString> AbstractSpiceKernel::hierarchyStart(Schematic* sch)
{
  QSet<QString> visited;
  if (sch != nullptr && !sch->getDocName().isEmpty()) firstVisit(sch->getDocName(), visited);
  return visited;
}

QString AbstractSpiceKernel::collectSpiceLibs(Schematic* sch)
{
  QStringList collected_spicelib;
  if (sch == nullptr) return QString();
  QSet<QString> visited = hierarchyStart(sch);
  collectSpiceLibsIn(sch, visited, collected_spicelib);
  return collected_spicelib.join("");
}


QStringList AbstractSpiceKernel::collectVerilogAFiles(Schematic *sch)
{
  QStringList collected;
  if (sch == nullptr) return collected;
  QSet<QString> visited = hierarchyStart(sch);
  collectVerilogAFilesIn(sch, visited, collected);
  return collected;
}

QStringList AbstractSpiceKernel::collectSpiceLibraryFiles(Schematic *sch)
{
  QStringList collected_spicelib;
  if (sch == nullptr) return collected_spicelib;
  QSet<QString> visited = hierarchyStart(sch);
  collectSpiceLibraryFilesIn(sch, visited, collected_spicelib);
  return collected_spicelib;
}


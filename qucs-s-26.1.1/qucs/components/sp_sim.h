/***************************************************************************
                                sp_sim.h
                               ----------
    begin                : Sat Aug 23 2003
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

#ifndef SP_SIM_H
#define SP_SIM_H

#include "simulation.h"


class SP_Sim : public qucs::component::SimulationComponent  {
private:
    QString xyce_netlist();
    QString ngspice_netlist();
    int getSPortsNumber();
    QString getSweepString();

    QStringList getNgspiceExtraVariables();
    QStringList getXyceExtraVariables();
public:
  SP_Sim();
  ~SP_Sim();
  Component* newOne();
  static Element* info(QString&, char* &, bool getNewOne=false);
  void recreate();
  QString spice_netlist(spicecompat::SpiceDialect dialect = spicecompat::SPICEDefault);
  QStringList getExtraVariables();
  /// The qucsator netlist, without the properties for ngspice alone.
  QString netlist() override;

  /// The file ngspice's wrsnp writes the S-parameters to (ngspice only):
  /// the Touchstone property's, relative to the schematic; empty for none.
  QString touchstoneExport() const;
  /// Its name in the work folder, where wrsnp writes it (a .control line
  /// lowers a path's case; Ngspice copies the file after the run).
  QString touchstoneWorkFile() const;
  /// The wrsnp options of the properties ("ri s hz"), or empty with \a why
  /// when one of them is not a word wrsnp takes.
  QString wrsnpOptions(QString* why = nullptr) const;
  /// Why the power sources' impedances keep S from one Touchstone file
  /// ("P1 50 Ohm, P2 75 Ohm": ngspice's S-parameters are each port's own,
  /// the file has one reference); empty when they are alike.
  QString portImpedanceMismatch() const;
};

#endif

/***************************************************************************
                          source_ac.h  -  description
                             -------------------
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

#ifndef SOURCE_AC_H
#define SOURCE_AC_H

#include "component.h"

class Source_ac : public Component  {
private:
  QString ngspice_netlist();
  QString xyce_netlist();
public:
  Source_ac();
  ~Source_ac();
  Component* newOne();
  static Element* info(QString&, char* &, bool getNewOne=false);
  /// A power source's impedance \a z read: a number, as the netlist writes
  /// it for SPICE and SPICE reads it (50 Ohm, 50 Ohms, 0.05 kOhm, 1k, 1 KOhm;
  /// empty: 0), its value in \a ohm and true; anything else - a parameter,
  /// an expression (2*Zref), in braces or not - false, \a expression its
  /// text without the braces, for ngspice to evaluate.
  static bool impedanceOf(const QString& z, double* ohm, QString* expression);
protected:
  QString spice_netlist(spicecompat::SpiceDialect dialect = spicecompat::SPICEDefault);
  QString netlist();
};

#endif

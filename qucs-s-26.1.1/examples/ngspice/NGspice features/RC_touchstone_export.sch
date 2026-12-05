<Qucs Schematic 26.1.2>
<Properties>
  <View=0,0,1300,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=RC_touchstone_export.dat>
  <DataDisplay=RC_touchstone_export.dpl>
  <OpenDisplay=0>
  <Script=RC_touchstone_export.m>
  <RunScript=0>
  <showFrame=0>
  <FrameText0=Title>
  <FrameText1=Drawn By:>
  <FrameText2=Date:>
  <FrameText3=Revision:>
</Properties>
<Symbol>
</Symbol>
<Components>
  <Pac P1 1 60 200 18 -26 1 1 "1" 1 "50 Ohm" 1 "0 dBm" 0 "1 GHz" 0 "26.85" 0>
  <GND * 1 60 260 0 0 0 0>
  <R RA 1 260 140 -26 15 0 0 "100" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <C CA 1 320 200 17 -26 0 1 "1n" 1 "" 0 "neutral" 0>
  <GND * 1 320 260 0 0 0 0>
  <R RB 1 380 140 -26 15 0 0 "100" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <Pac P2 1 480 200 18 -26 1 1 "2" 1 "50 Ohm" 1 "0 dBm" 0 "1 GHz" 0 "26.85" 0>
  <GND * 1 480 260 0 0 0 0>
  <.SP SP1 1 60 340 0 79 0 0 "log" 1 "100 kHz" 1 "100 MHz" 1 "31" 1 "no" 0 "1" 0 "2" 0 "no" 0 "no" 0 "rcexport.s2p" 1 "ri" 0 "s" 0 "hz" 0>
</Components>
<Wires>
  <60 230 60 260 "" 0 0 0 "">
  <60 140 60 170 "" 0 0 0 "">
  <60 140 230 140 "in" 90 110 0 "">
  <290 140 320 140 "" 0 0 0 "">
  <320 140 350 140 "" 0 0 0 "">
  <320 140 320 170 "" 0 0 0 "">
  <320 230 320 260 "" 0 0 0 "">
  <410 140 480 140 "out" 430 110 0 "">
  <480 140 480 170 "" 0 0 0 "">
  <480 230 480 260 "" 0 0 0 "">
</Wires>
<Diagrams>
  <Rect 700 330 500 280 3 #c0c0c0 1 10 1 100000 1 1e+08 1 0 0.2 1 1 -1 0.5 1 315 0 225 1 0 0 3 -1 "frequency (Hz)" "|S|" "">
	<"ngspice/ac.s_2_1" #0000ff 2 3 0 0 0>
	<"ngspice/ac.s_1_1" #ff0000 2 3 0 0 0>
  </Rect>
</Diagrams>
<Paintings>
  <Text 40 520 12 #000000 0 "An S-parameter simulation writing a Touchstone file. SP1 sweeps the RC two-port (100 Ohm,\n1 nF to ground, 100 Ohm) between the 50 Ohm ports P1 and P2, and its Touchstone property\nnames a file: after the analysis ngspice's wrsnp command writes the S-parameters, and\nQucs-S puts the file beside this schematic as rcexport.s2p. Double-click SP1 for the\nfile's format (ri, ma, db), its parameters (s, y, z) and its frequency unit; leave the file\nempty to write none. The file is Touchstone 1, for any number of ports. rctwoport.s2p,\nwhich the Touchstone n-port and Touchstone transfer examples read, holds the same\nS-parameters. Needs an ngspice with the wrsnp command (Ngspice-OpenVAF-Enhancements).\nWhere this folder cannot be written (an installed example), copy the schematic first.">
</Paintings>

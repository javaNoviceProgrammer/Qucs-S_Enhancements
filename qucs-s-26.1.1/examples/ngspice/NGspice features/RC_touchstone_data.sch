<Qucs Schematic 26.1.2>
<Properties>
  <View=0,0,1300,1000,1,0,0>
  <Grid=10,10,1>
  <DataSet=RC_touchstone_data.dat>
  <DataDisplay=RC_touchstone_data.dpl>
  <OpenDisplay=0>
  <Script=RC_touchstone_data.m>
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
  <.SP SP1 1 60 340 0 79 0 0 "log" 1 "100 kHz" 1 "100 MHz" 1 "31" 1 "no" 0 "1" 0 "2" 0 "no" 0 "no" 0 "" 0 "ri" 0 "s" 0 "hz" 0>
  <.SNP TS1 1 330 340 0 79 0 0 "rctwoport.s2p" 1 "" 0 "yes" 1>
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
	<"ngspice/ts1.ac.s_2_1" #0000ff 3 3 0 0 0>
	<"ngspice/sp1.ac.s_2_1" #ff0000 1 3 1 0 0>
	<"ngspice/ts1.ac.s_1_1" #00aa00 3 3 0 0 0>
	<"ngspice/sp1.ac.s_1_1" #ff0000 1 3 1 0 0>
  </Rect>
  <Rect 700 690 500 280 3 #c0c0c0 1 11 1 100000 1 1e+08 1 0 1 2 1 -1 0.5 1 315 0 225 1 0 0 3 -1 "frequency (Hz)" "k, mu (log)" "">
	<"ngspice/ts1.ac.k" #0000ff 2 3 0 0 0>
	<"ngspice/ts1.ac.mu" #00aa00 2 3 0 0 0>
  </Rect>
</Diagrams>
<Paintings>
  <Text 40 560 12 #000000 0 "A Touchstone file read into the dataset. TS1, the Touchstone data simulation,\nreads rctwoport.s2p with ngspice's rdsnp command, under the names an\nS-parameter simulation gives its results; SP1 simulates the RC two-port the\nfile was made from (100 Ohm, 1 nF to ground, 100 Ohm). Above right, S21 and\nS11 of the file (blue, green) lie on those of the circuit (red, thin); with\ntwo frequency analyses, each one's names begin with its own (ts1, sp1).\nStability is on, so TS1 adds the two-port's stability factors (ngspice's\nrfstab): the Rollett factor k and mu, both above 1 for this passive network\n(below right), the source's mu, magdelta, gmax, msg and stable. A file with\nnoise parameters adds NFmin, SOpt and Rn, under the block's name and noise.\nDouble-click TS1 for the file, a port count for a file whose name does not\ngive it, and stability. Needs an ngspice with the rdsnp and rfstab commands\n(Ngspice-OpenVAF-Enhancements).">
</Paintings>

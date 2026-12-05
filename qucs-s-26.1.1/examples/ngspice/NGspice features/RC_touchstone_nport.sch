<Qucs Schematic 26.1.2>
<Properties>
  <View=0,0,1300,1000,1,0,0>
  <Grid=10,10,1>
  <DataSet=RC_touchstone_nport.dat>
  <DataDisplay=RC_touchstone_nport.dpl>
  <OpenDisplay=0>
  <Script=RC_touchstone_nport.m>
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
  <Vac V1 1 60 200 18 -26 1 1 "1 V" 1 "2 MHz" 0 "0" 0 "0" 0>
  <GND * 1 60 260 0 0 0 0>
  <R RS1 1 160 140 -26 15 0 0 "50" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <SnpNport N1 1 280 140 -26 -60 0 0 "rctwoport.s2p" 1 "native" 0 "0.1" 0 "no" 0 "80" 0 "" 0 "2" 0>
  <GND * 1 280 170 0 0 0 0>
  <R RL1 1 380 200 15 -26 0 1 "50" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <GND * 1 380 260 0 0 0 0>
  <R RS2 1 160 360 -26 15 0 0 "50" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <R RA 1 260 360 -26 15 0 0 "100" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <C CA 1 320 420 17 -26 0 1 "1n" 1 "" 0 "neutral" 0>
  <GND * 1 320 480 0 0 0 0>
  <R RB 1 380 360 -26 15 0 0 "100" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <R RL2 1 480 420 15 -26 0 1 "50" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <GND * 1 480 480 0 0 0 0>
  <.AC AC1 1 60 560 0 45 0 0 "log" 1 "100 kHz" 1 "100 MHz" 1 "61" 1 "no" 0>
  <.TR TR1 1 300 560 0 75 0 0 "lin" 1 "0" 1 "2 us" 1 "401" 0 "Trapezoidal" 0 "2" 0 "1 ns" 0 "1e-16" 0 "150" 0 "0.001" 0 "1 pA" 0 "1 uV" 0 "26.85" 0 "1e-3" 0 "1e-6" 0 "1" 0 "CroutLU" 0 "no" 0 "yes" 0 "0" 0>
</Components>
<Wires>
  <60 230 60 260 "" 0 0 0 "">
  <60 140 60 170 "" 0 0 0 "">
  <60 140 100 140 "in" 70 110 0 "">
  <100 140 130 140 "" 0 0 0 "">
  <100 140 100 360 "" 0 0 0 "">
  <100 360 130 360 "" 0 0 0 "">
  <190 140 250 140 "" 0 0 0 "">
  <310 140 380 140 "out1" 330 110 0 "">
  <380 140 380 170 "" 0 0 0 "">
  <380 230 380 260 "" 0 0 0 "">
  <190 360 230 360 "" 0 0 0 "">
  <290 360 320 360 "" 0 0 0 "">
  <320 360 350 360 "" 0 0 0 "">
  <320 360 320 390 "" 0 0 0 "">
  <320 450 320 480 "" 0 0 0 "">
  <410 360 480 360 "out2" 430 330 0 "">
  <480 360 480 390 "" 0 0 0 "">
  <480 450 480 480 "" 0 0 0 "">
</Wires>
<Diagrams>
  <Rect 700 330 500 280 3 #c0c0c0 1 11 1 100000 1 1e+08 1 0 1 0.2 1 -1 0.5 1 315 0 225 1 0 0 3 -1 "frequency (Hz)" "|v(out)| (V)" "">
	<"ngspice/ac.v(out1)" #0000ff 3 3 0 0 0>
	<"ngspice/ac.v(out2)" #ff0000 1 3 1 0 0>
  </Rect>
  <Rect 700 720 500 280 3 #c0c0c0 1 00 1 0 1 2e-06 1 -0.1 1 0.1 1 -1 0.5 1 315 0 225 1 0 0 0 -1 "time (s)" "v(out) (V)" "">
	<"ngspice/tran.v(out1)" #0000ff 3 3 0 0 0>
	<"ngspice/tran.v(out2)" #ff0000 1 3 1 0 0>
  </Rect>
</Diagrams>
<Paintings>
  <Text 40 680 12 #000000 0 "A Touchstone file in a schematic. rctwoport.s2p holds the S-parameters of the RC\ntwo-port drawn below N1 (100 Ohm, 1 nF to ground, 100 Ohm). N1, the Touchstone n-port\n(file components), is that file: before the circuit is read, ngspice's snp command fits\nit to a rational model and the built-in nport device simulates it - in AC, transient,\nnoise, pole-zero and S-parameter analyses alike. Both paths are driven alike and\nloaded with 50 Ohm: v(out1) (blue) lies on v(out2) (red, thin) in the AC sweep\nand in the transient of the 2 MHz sine. The fit is written beside a copy of the\nfile in the simulation's work folder; this folder is left as it is.\nDouble-click N1 for the backend (native or osdi) and the fit's options.\nNeeds an ngspice with the snp command (Ngspice-OpenVAF-Enhancements).">
</Paintings>

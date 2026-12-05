<Qucs Schematic 26.1.2>
<Properties>
  <View=0,0,1300,950,1,0,0>
  <Grid=10,10,1>
  <DataSet=RC_touchstone_xfer.dat>
  <DataDisplay=RC_touchstone_xfer.dpl>
  <OpenDisplay=0>
  <Script=RC_touchstone_xfer.m>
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
  <SnpXfer XF1 1 280 160 -26 -100 0 0 "rctwoport.s2p" 1 "2" 1 "1" 1 "auto" 0 "vd" 0 "vd" 0 "2" 0>
  <GND * 1 250 180 0 0 0 0>
  <GND * 1 310 180 0 0 0 0>
  <R RL1 1 380 200 15 -26 0 1 "1 kOhm" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <GND * 1 380 260 0 0 0 0>
  <Vac V2 1 60 420 18 -26 1 1 "2 V" 1 "2 MHz" 0 "0" 0 "0" 0>
  <GND * 1 60 480 0 0 0 0>
  <R RS2 1 160 360 -26 15 0 0 "50" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <R RA 1 260 360 -26 15 0 0 "100" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <C CA 1 320 420 17 -26 0 1 "1n" 1 "" 0 "neutral" 0>
  <GND * 1 320 480 0 0 0 0>
  <R RB 1 380 360 -26 15 0 0 "100" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <R RL2 1 480 420 15 -26 0 1 "50" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <GND * 1 480 480 0 0 0 0>
  <.AC AC1 1 60 560 0 45 0 0 "log" 1 "100 kHz" 1 "100 MHz" 1 "31" 1 "no" 0>
</Components>
<Wires>
  <60 230 60 260 "" 0 0 0 "">
  <60 140 60 170 "" 0 0 0 "">
  <60 140 250 140 "in" 70 110 0 "">
  <310 140 380 140 "out1" 330 110 0 "">
  <380 140 380 170 "" 0 0 0 "">
  <380 230 380 260 "" 0 0 0 "">
  <60 450 60 480 "" 0 0 0 "">
  <60 360 60 390 "" 0 0 0 "">
  <60 360 130 360 "" 0 0 0 "">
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
  <Rect 700 330 500 280 3 #c0c0c0 1 11 1 100000 1 1e+08 1 0 1 0.4 1 -1 0.5 1 315 0 225 1 0 0 3 -1 "frequency (Hz)" "|v(out)| (V)" "">
	<"ngspice/ac.v(out1)" #0000ff 3 3 0 0 0>
	<"ngspice/ac.v(out2)" #ff0000 1 3 1 0 0>
  </Rect>
</Diagrams>
<Paintings>
  <Text 40 700 12 #000000 0 "One element of a Touchstone file as a transfer function. XF1, the Touchstone transfer\n(file components), reads S21 of rctwoport.s2p - the S-parameters of the RC two-port drawn\nbelow it (100 Ohm, 1 nF to ground, 100 Ohm) - with ngspice's XSPICE xfer model, and makes\nits output that times its input: 1 V in, v(out1) is S21. The circuit itself, driven by 2 V\nthrough 50 Ohm into 50 Ohm, gives S21 as well: v(out1) (blue) lies on v(out2) (red, thin).\nxfer works in AC analyses, and reads Touchstone 1 files whose frequencies are in Hz (it\ntakes any unit for Hz, so Qucs-S refuses other files); for every analysis and any file,\nuse the Touchstone n-port. Double-click XF1 for the element (row and column), the format,\nand whether its input and output are voltages or currents.">
</Paintings>

MAKEFLAGS += --silent -j20

all: png stl */README.md

%.stl:	%.scad
	echo "Making $@"
	/Applications/OpenSCAD.app/Contents/MacOS/OpenSCAD $< -o $@
	echo "Made $@"

stl: 	Faikout/Faikout[TCB].stl FaikoutETH/Faikout[TCB].stl FaikoutPOE/Faikout[TCB].stl FaikoutIR/Faikout[TCB].stl

png:	$(patsubst %.kicad_pcb,%.png,$(wildcard */*.kicad_pcb)) ../ESP/release/*.png

../ESP/release/Faikout.png: Faikout/Faikout.png
	magick $< -resize 320x240 $@

../ESP/release/Faikout-panel.png: Faikout/Faikout-panel.png
	magick $< -resize 320x240 $@

../ESP/release/FaikoutETH.png: FaikoutETH/Faikout.png
	magick $< -resize 320x240 $@

../ESP/release/FaikoutETH-panel.png: FaikoutETH/Faikout-panel.png
	magick $< -resize 320x240 $@

../ESP/release/FaikoutPOE.png: FaikoutPOE/Faikout.png
	magick $< -resize 320x240 $@

../ESP/release/FaikoutPOE-panel.png: FaikoutPOE/Faikout-panel.png
	magick $< -resize 320x240 $@

Faikout/FaikoutC.scad: Faikout/Faikout.kicad_pcb PCBCase/case
	PCBCase/case -o $@ $< --edge=2 --top=7 --bottom=3 --pcb=2 --split-file --lip-type=1

FaikoutETH/FaikoutC.scad: FaikoutETH/Faikout.kicad_pcb PCBCase/case
	PCBCase/case -o $@ $< --edge=2 --top=7 --bottom=3 --pcb=2 --split-file --bump=6 --top-bump=4

FaikoutPOE/FaikoutC.scad: FaikoutPOE/Faikout.kicad_pcb PCBCase/case
	PCBCase/case -o $@ $< --edge=2 --top=11 --bottom=3 --pcb=2 --split-file

FaikoutIR/FaikoutC.scad: FaikoutPOE/Faikout.kicad_pcb PCBCase/case
	PCBCase/case -o $@ $< --edge=2 --top=7 --bottom=3 --pcb=2 --split-file 

PCBCase/clean: PCBCase/clean.c
	make -C PCBCase

PCBCase/case: PCBCase/case.c
	make -C PCBCase

%.png:	%.kicad_pcb PCBCase/clean PCBCase/render
	PCBCase/render $<

%/README.md: %/*.kicad_pcb %/*.stl PCBCase/readme
	PCBCase/readme $@

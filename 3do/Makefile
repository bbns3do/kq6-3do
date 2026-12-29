# 3DO build for the KQ6 port. Run from port/: make -f 3do/Makefile
DK      = /home/claude/3do-devkit
BUILD   = build3do
FS      = $(BUILD)/takeme
ISO     = $(BUILD)/kq6.iso
INC     = -I$(DK)/include/3do -I$(DK)/include/community
CFLAGS  = -O2 -zpno_check_stack -bigend -za1 -zi4 -fpu none -arch 3 -apcs "3/32/nofp/swst/wide/softfp" -DTDO -DRES_BUDGET=200000UL $(EXTRA) $(INC)
LDFLAGS = -match 0x1 -nodebug -noscanlib -nozeropad -remove -aif -reloc -dupok -ro-base 0
LIBDIR  = $(DK)/lib
LIBS    = $(LIBDIR)/3do/graphics.lib $(LIBDIR)/3do/input.lib $(LIBDIR)/3do/filesystem.lib \
          $(LIBDIR)/3do/lib3do.lib $(LIBDIR)/3do/string.lib $(LIBDIR)/3do/swi.lib \
          $(LIBDIR)/3do/operamath.lib $(LIBDIR)/3do/exampleslib.lib $(LIBDIR)/3do/audio.lib \
          $(LIBDIR)/3do/music.lib $(LIBDIR)/3do/cpluslib.lib $(LIBDIR)/community/libc.lib
SRCS    = src/util.c src/res.c src/gfx.c src/vm.c src/kernel.c src/sound.c src/fileio.c src/savegame.c src/lzrc.c src/avoidpath.c src/kernel11.c src/speech.c src/pak.c src/movie.c src/help.c src/arena.c 3do/plat_3do.c 3do/audio_3do.c
OBJS    = $(SRCS:%.c=$(BUILD)/%.o) $(BUILD)/mem.o
STACK   = 98304

all: $(ISO)

# test disc: make -f 3do/Makefile BUILD=build3do_at EXTRA=-DAUTOTEST AT=script.txt

$(BUILD)/%.o: %.c src/sci.h src/vm.h
	@mkdir -p $(dir $@)
	armcc $(CFLAGS) -c $< -o $@

$(BUILD)/mem.o: 3do/mem.s
	@mkdir -p $(BUILD)
	armasm -bigend -fpu none -arch 3 -apcs "3/32/nofp/swst" 3do/mem.s -o $@

$(BUILD)/LaunchMe: $(OBJS)
	armlink -o $@ $(LDFLAGS) $(LIBDIR)/3do/cstartup.o $(LIBS) $(OBJS)
	modbin --name="KQ6" --time --stack=$(STACK) $@ $@

$(ISO): $(BUILD)/LaunchMe 3do/BannerScreen disc/banner.img
	rm -rf $(FS) && mkdir -p $(FS)/kq6data
	cp -r $(DK)/takeme/System $(FS)/
	cp $(DK)/takeme/signatures $(DK)/takeme/rom_tags $(DK)/takeme/AppStartup $(DK)/takeme/BannerScreen $(FS)/ 2>/dev/null || true
	cp 3do/BannerScreen $(FS)/BannerScreen
	cp $(BUILD)/LaunchMe $(FS)/LaunchMe
	cp -r disc/* $(FS)/kq6data/
	if [ -n "$(AT)" ]; then cp $(AT) $(FS)/autotest.txt; fi
	3dt pack $(FS) -o $@

clean:
	rm -rf $(BUILD)

# the system shows BannerScreen at once, so it is black; the banner itself
# fades in from the game (disc/banner.img)
3do/BannerScreen: tools/mkbanner.py
	python3 tools/mkbanner.py --black 3do/BannerScreen

disc/banner.img: 3do/banner.png tools/mkbanner.py
	python3 tools/mkbanner.py --raw 3do/banner.png disc/banner.img

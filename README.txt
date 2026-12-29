King's Quest VI: Heir Today, Gone Tomorrow (CD) for the 3DO
Version 1.0b (initial beta)

A port of the KQ6 CD release (1.000.00G) to the 3DO: a C89 SCI1.1 interpreter
with a Portfolio 2.5 platform layer.


BUILDING THE ISO

The disc/ folder holds the converted game data, so the ISO builds straight
from this package:

    source <3do-devkit>/activate-env
    make -f 3do/Makefile                  # -> build3do/kq6.iso

Linux test build (runs the game headless from disc/):

    make -f Makefile.host kq6
    build/kq6 -d disc -i tests/title.txt


REBUILDING disc/ FROM THE ORIGINAL KQ6 CD FILES

    python3 tools/kq6pack.py  <KQ6 dir> data
    python3 tools/kq6audio.py <KQ6 dir> audio
    gcc -O2 -o build/gmrender tools/gmrender.c $(pkg-config --cflags --libs fluidsynth) -lm
    for f in data/*.SND; do n=$(basename $f .SND); build/gmrender GeneralUser-GS.sf2 $f music/$n.MUS; done
    build/gmrender -pcm audio/24.raw 22050 music/24.MUS
    build/gmrender -pcm audio/11.raw 11025 music/11.MUS
    python3 tools/mkdisc.py data audio music disc

Music is the General MIDI tracks rendered with FluidSynth and the GeneralUser GS
SoundFont, stored as 16 kHz mono SDX2 in disc/MUSIC.PAK.


CONTROLS

    D-pad        move the pointer (hold R for fast)
    A            click
    B            next cursor (walk / look / hand / talk)
    C            cancel (Esc)
    X            inventory
    Start        Enter
    L            guidebook help (the map in the catacombs maze)

Move the pointer to the top of the screen for the icon bar. The control panel
(rightmost icon) has Save, Restore, Speech/Text, the volume and speed sliders,
the CURSOR slider (pointer speed) and MEMORY, a save-memory manager that lists
every file in the 3DO's save memory and can delete them. The pointer speed and
volume are kept between sessions.


KNOWN LIMITATIONS

- Speech or text, not both at once (as on the original CD).
- Picture fill patterns are solid and there are no picture transitions.

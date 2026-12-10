# RSVP-UNIX
a TUI rsvp reader

run on freebsd

# install on freebsd
```sh
git clone https://github.com/ferre455/RSVP-UNIX/
cd RSVP-UNIX
cc -O2 -Wall -o rsvp rsvp.c -lncursesw
mkdir -p ~/bin && install -m 755 rsvp ~/bin/rsvp

```
# on linux
```sh
git clone https://github.com/ferre455/RSVP-UNIX/
cd RSVP-UNIX
gcc -O2 -Wall -o rsvp rsvp.c $(pkg-config --cflags --libs ncursesw)
mkdir -p ~/.local/bin && install -m 755 rsvp ~/.local/bin/rsvp

```
#note
make sure you have ncurses installed

usage instructions are found with 

```sh
rsvp -h
```
yeah btw havent tested yet on freebsd

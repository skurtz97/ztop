# shellcheck disable=SC2283,SC2046,SC2068,SC1089
# ^ our linter reads this as shell: `NAME = value` and `$(CFLAGS)` are make.
.POSIX:
.SUFFIXES:
.SUFFIXES: .c .o

# ztop - what z/OS has where, for a systems programmer over ssh.
#
#   make            build ./ztop (z/OS, 64-bit ASCII, links external libzsys)
#   make libs       build reusable static library libtui.a
#   make auth       set APF and program-control attributes on ./ztop (z/OS)
#   make install    install ztop to $(DESTDIR)$(SBINDIR) with auth bits (z/OS)
#   make install-libs install libtui.a and headers to $(PREFIX)
#   make check      run it against storage, system and jobs
#   make test       libtui and leakcheck tests on Linux
#   make tidy       clang-tidy over what Linux can compile
#   make demo       tui/demo, the library on its own
#   make listing    z/OS: formatted Open XL listings in build/listing/
#   make clean      remove what the targets above write
#
# Strict POSIX make (IBM z/OS make compatible: no :=, ?=, ifeq, $(shell),
# or pattern rules).

CC       = ibm-clang
CSTD     = -std=c23
WARN     = -Wall -Wextra -Wshadow -Wpedantic
CFLAGS   = $(CSTD) $(WARN) -O3 -m64 -fzos-le-char-mode=ascii -fzos-extensions \
           -D_XOPEN_SOURCE=500 -D_POSIX_C_SOURCE=200112L
LIBZSYS  = $(HOME)/.local
CPPFLAGS = -Itui -I$(LIBZSYS)/include
# AC(1) sets the APF authorization code in the program object (needed
# for extattr +a to grant APF).  Quoted: the z/OS shell reads `(` in an
# unquoted word as a syntax error.
LDFLAGS  = -Wl,'-bAC(1)'
ZSYS_LIB = $(LIBZSYS)/lib/libzsys.x

AR       = ar
TUI_OBJ  = tui/tui.o
TUI_HDR  = tui/tui.h

PREFIX     = /usr/local
SBINDIR    = $(PREFIX)/sbin
LIBDIR     = $(PREFIX)/lib
INCLUDEDIR = $(PREFIX)/include

LISTDIR  = build/listing
LISTFMT  = ibm-clang-listing-formatter
LISTSRCS = src/ztop.c tui/tui.c

TESTCC    = cc
TESTFLAGS = -std=c23 -g -O1 -Wall -Wextra -Wshadow -Wpedantic \
            -D_XOPEN_SOURCE=500 -D_POSIX_C_SOURCE=200112L

all:
	@uname -s | grep OS/390 > /dev/null || \
	    { echo "ztop builds only on z/OS; this tree is a backup copy"; exit 1; }
	$(MAKE) ztop

tag:
	@-chtag -t -c ISO8859-1 Makefile README.md DESIGN.md docs/*.md tests/*.sh tests/*.py
	@-chtag -t -c ISO8859-1 src/*.c tui/*.c tui/*.h
	@-chtag -t -c ISO8859-1 tui/Makefile tui/README.md tui/libtui.pc.in tui/test_tui.c tui/demo.c

ztop: src/ztop.o libtui.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/ztop.o libtui.a $(ZSYS_LIB)

libs: libtui.a

libtui.a: $(TUI_OBJ)
	rm -f $@
	$(AR) rcs $@ $(TUI_OBJ)

src/ztop.o: src/ztop.c $(TUI_HDR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ src/ztop.c

tui/tui.o: tui/tui.c tui/tui.h
	$(CC) $(CFLAGS) -Itui -c -o $@ tui/tui.c

check: ztop
	./ztop
	./ztop -a sqa
	./ztop -a pvt
	./ztop -j

test: tui/test_tui.c tui/tui.c
	$(TESTCC) $(TESTFLAGS) -Itui -o tui/test_tui tui/test_tui.c tui/tui.c
	./tui/test_tui
	@sh tests/leakcheck.sh --selftest

demo: tui/demo.c tui/tui.c
	$(TESTCC) $(TESTFLAGS) -Itui -o tui/demo tui/demo.c tui/tui.c

tidy:
	clang-tidy tui/tui.c tui/test_tui.c tui/demo.c -- \
	    $(TESTFLAGS) -Itui

leakcheck: ztop
	@sh tests/leakcheck.sh ./ztop

auth: ztop
	extattr +ap ./ztop
	ls -E ./ztop

install: ztop
	mkdir -p $(DESTDIR)$(SBINDIR)
	cp ztop $(DESTDIR)$(SBINDIR)/ztop
	chmod 755 $(DESTDIR)$(SBINDIR)/ztop
	extattr +ap $(DESTDIR)$(SBINDIR)/ztop
	ls -E $(DESTDIR)$(SBINDIR)/ztop

install-libs: libs
	mkdir -p $(DESTDIR)$(LIBDIR)/pkgconfig $(DESTDIR)$(INCLUDEDIR)/tui
	cp libtui.a $(DESTDIR)$(LIBDIR)/libtui.a
	cp $(TUI_HDR) $(DESTDIR)$(INCLUDEDIR)/tui/
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' \
	    -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' tui/libtui.pc.in \
	    > $(DESTDIR)$(LIBDIR)/pkgconfig/libtui.pc

listing:
	@mkdir -p $(LISTDIR)
	@for f in $(LISTSRCS); do \
	    b=`basename $$f .c`; \
	    $(CC) $(CFLAGS) $(CPPFLAGS) \
	        -mzos-listing=json -mzos-listing-file-name=$(LISTDIR)/$$b.json \
	        -c $$f -o $(LISTDIR)/$$b.o || exit 1; \
	    $(LISTFMT) -o $(LISTDIR)/$$b.lst $(LISTDIR)/$$b.json || exit 1; \
	    echo "$(LISTDIR)/$$b.lst"; \
	done

clean:
	rm -rf $(LISTDIR)
	rm -f ztop libtui.a src/ztop.o $(TUI_OBJ) tui/test_tui tui/demo

# shellcheck disable=SC2283,SC2046,SC2068,SC1089
# ^ our linter reads this as shell: `NAME = value` and `$(CFLAGS)` are make.
.POSIX:
.SUFFIXES:
.SUFFIXES: .c .o

# ztop - what z/OS has where, for a systems programmer over ssh.
#
#   make            build ./ztop (z/OS)
#   make libs       build reusable static libraries libzsys.a and libtui.a
#   make auth       set APF and program-control attributes on ./ztop (z/OS)
#   make install    install ztop to $(DESTDIR)$(SBINDIR) with auth bits (z/OS)
#   make install-libs install libzsys.a, libtui.a, and headers to $(PREFIX)
#   make check      run it against storage, system and jobs
#   make test       parser and library under clang on Linux (sanitizers)
#   make tidy       clang-tidy over what Linux can compile
#   make demo       tui/demo, the library on its own
#   make listing    z/OS: formatted Open XL listings in build/listing/
#   make clean      remove what the targets above write
#
# z/OS only for ./ztop: VSMLIST, the PSA and the ASVT do not exist
# elsewhere, so `make` on another host says so and stops.  The Linux
# build is a development aid -- it runs the sanitizers over the parser
# and the library -- not a platform: behaviour is checked on z/OS with
# `make check` and `make leakcheck`.
#
# The build is POSIX make, the make z/OS ships: no :=, no ?=, no ifeq,
# no $(shell), no pattern rules.  One more z/OS make trait: a recipe line
# holding a pipeline *and* a || spins it, so the pipeline is
# parenthesised.

CC       = ibm-clang
CSTD     = -std=c23
WARN     = -Wall -Wextra -Wshadow -Wpedantic
CFLAGS   = $(CSTD) $(WARN) -O3 -m64 -D_XOPEN_SOURCE=500 \
           -D_POSIX_C_SOURCE=200112L
CPPFLAGS = -Itui
# AC(1) sets the APF authorization code in the program object (needed
# for extattr +a to grant APF).  Quoted: the z/OS shell reads `(` in an
# unquoted word as a syntax error.
LDFLAGS  = -Wl,'-bAC(1)'

# The .S suffix sends the stub through clang's preprocessor; -P drops
# the line markers HLASM would read as statements, and -fno-integrated-as
# hands the result to HLASM.  That path writes its own tagged temporary,
# so the checked-out ASCII source needs no chtag first.
ASFLAGS  = -fno-integrated-as -Xpreprocessor -P

# Reusable static libraries:
#   libzsys.a -- z/OS system/storage/USS/JES2/EMCS collectors (no TUI)
#   libtui.a  -- terminal UI toolkit (no z/OS dependency)
AR = ar
ZSYS_COBJ = src/vsm.o src/sys.o src/uss.o src/mdb.o src/zmcs.o src/jes.o
ZSYS_AOBJ = src/zvslist.o src/zmcs_asm.o src/zssi.o
ZSYS_HDR  = src/zsys.h src/vsm.h src/sys.h src/uss.h src/mdb.h src/zmcs.h src/jes.h src/zssi.h
TUI_OBJ   = tui/tui.o
TUI_HDR   = tui/tui.h

# Install destinations (z/OS): sbin because the console needs APF.
PREFIX     = /usr/local
SBINDIR    = $(PREFIX)/sbin
LIBDIR     = $(PREFIX)/lib
INCLUDEDIR = $(PREFIX)/include

# Open XL 2.2 listing output (-mzos-listing=json) and its formatter.
LISTDIR  = build/listing
LISTFMT  = ibm-clang-listing-formatter
LISTSRCS = src/ztop.c src/vsm.c src/sys.c src/uss.c src/mdb.c src/zmcs.c \
           src/jes.c tui/tui.c

# What Linux can compile: no z/OS services, no terminal.
TESTCC    = cc
TESTFLAGS = -std=c23 -g -O1 -Wall -Wextra -Wshadow -Wpedantic \
            -D_XOPEN_SOURCE=500 -D_POSIX_C_SOURCE=200112L

# Language Environment sees every heap request the program makes.  Its
# storage report is therefore the leak test a z/OS user can run: if the
# gets and the frees differ by the end of the enclave, something was
# allocated and never freed.  HEAPCHK(ON) additionally walks the heap at
# every call, so a double free or an overlay abends instead of hiding.

all:
	@uname -s | grep OS/390 > /dev/null || \
	    { echo "ztop builds only on z/OS; this tree is a backup copy"; exit 1; }
	$(MAKE) ztop

# The working tree arrives tagged ISO8859-1 from .gitattributes, so this is
# only for a tree that predates that file or a file written by hand.  The
# tag matters because make, sh, awk and the compiler read these files
# through the EBCDIC converter and see ASCII, not EBCDIC.  Not the default
# goal: `make` builds the program, `make tag` tags.
tag:
	@-chtag -t -c ISO8859-1 Makefile README.md DESIGN.md libzsys.pc.in docs/*.md tests/*.sh tests/*.py
	@-chtag -t -c ISO8859-1 src/*.c src/*.h src/*.S src/*.s tui/*.c tui/*.h
	@-chtag -t -c ISO8859-1 tui/Makefile tui/README.md tui/libtui.pc.in tui/test_tui.c tui/demo.c

ztop: src/ztop.o libzsys.a libtui.a
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/ztop.o libzsys.a libtui.a

libs: libzsys.a libtui.a

libzsys.a: $(ZSYS_COBJ) $(ZSYS_AOBJ)
	rm -f $@
	$(AR) rcs $@ $(ZSYS_COBJ) $(ZSYS_AOBJ)

libtui.a: $(TUI_OBJ)
	rm -f $@
	$(AR) rcs $@ $(TUI_OBJ)

src/ztop.o: src/ztop.c $(ZSYS_HDR) $(TUI_HDR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc -c -o $@ src/ztop.c

src/vsm.o: src/vsm.c src/vsm.h
	$(CC) $(CFLAGS) -Isrc -c -o $@ src/vsm.c

src/sys.o: src/sys.c src/sys.h
	$(CC) $(CFLAGS) -Isrc -c -o $@ src/sys.c

src/uss.o: src/uss.c src/uss.h
	$(CC) $(CFLAGS) -Isrc -c -o $@ src/uss.c

src/mdb.o: src/mdb.c src/mdb.h
	$(CC) $(CFLAGS) -Isrc -c -o $@ src/mdb.c

src/zmcs.o: src/zmcs.c src/zmcs.h
	$(CC) $(CFLAGS) -Isrc -c -o $@ src/zmcs.c

src/jes.o: src/jes.c src/jes.h src/zssi.h
	$(CC) $(CFLAGS) -Isrc -c -o $@ src/jes.c

tui/tui.o: tui/tui.c tui/tui.h
	$(CC) $(CFLAGS) -Itui -c -o $@ tui/tui.c

src/zvslist.o: src/zvslist.S
	$(CC) $(CFLAGS) $(ASFLAGS) -c -o $@ src/zvslist.S

# zmcs.s is plain assembler on purpose: the .S path puts the source
# through clang's preprocessor, and that squeezes the runs of blanks
# which hold a continuation character in column 72.  A macro call that
# needs more than one line cannot survive it, and this stub has no
# #ifdef to justify the preprocessor anyway.
src/zmcs_asm.o: src/zmcs.s
	$(CC) $(CFLAGS) -fno-integrated-as -c -o $@ src/zmcs.s

src/zssi.o: src/zssi.s
	$(CC) $(CFLAGS) -fno-integrated-as -c -o $@ src/zssi.s

check: ztop
	./ztop
	./ztop -a sqa
	./ztop -a pvt
	./ztop -j

test: tests/test_vsm.c tests/test_sys.c tests/test_mdb.c tests/test_jes.c \
    src/vsm.c src/sys.c src/mdb.c src/jes.c tui/test_tui.c tui/tui.c
	$(TESTCC) $(TESTFLAGS) -o tests/test_vsm tests/test_vsm.c src/vsm.c
	./tests/test_vsm
	$(TESTCC) $(TESTFLAGS) -Isrc -o tests/test_sys tests/test_sys.c src/sys.c
	./tests/test_sys
	$(TESTCC) $(TESTFLAGS) -Isrc -o tests/test_mdb tests/test_mdb.c src/mdb.c
	./tests/test_mdb
	$(TESTCC) $(TESTFLAGS) -Isrc -o tests/test_jes tests/test_jes.c src/jes.c
	./tests/test_jes
	$(TESTCC) $(TESTFLAGS) -Itui -o tui/test_tui tui/test_tui.c tui/tui.c
	./tui/test_tui
	@sh tests/leakcheck.sh --selftest

demo: tui/demo.c tui/tui.c
	$(TESTCC) $(TESTFLAGS) -Itui -o tui/demo tui/demo.c tui/tui.c

# ztop.c needs the z/OS headers, so the tidy pass covers everything else:
# the parser, the system helpers, the library and their tests.
tidy:
	clang-tidy src/vsm.c src/sys.c src/uss.c src/mdb.c src/zmcs.c src/jes.c \
	    tui/tui.c tests/test_vsm.c tests/test_sys.c tests/test_mdb.c \
	    tests/test_jes.c tui/test_tui.c tui/demo.c -- \
	    $(TESTFLAGS) -Isrc -Itui

leakcheck: ztop
	@sh tests/leakcheck.sh ./ztop

# The console needs APF: extattr marks this file (+a APF, +p program
# controlled), and the user needs READ on MVS.MCSOPER.<consname>.
# ztop is started with -c.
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
	mkdir -p $(DESTDIR)$(LIBDIR)/pkgconfig $(DESTDIR)$(INCLUDEDIR)/zsys $(DESTDIR)$(INCLUDEDIR)/tui
	cp libzsys.a $(DESTDIR)$(LIBDIR)/libzsys.a
	cp libtui.a $(DESTDIR)$(LIBDIR)/libtui.a
	cp $(ZSYS_HDR) $(DESTDIR)$(INCLUDEDIR)/zsys/
	cp $(TUI_HDR) $(DESTDIR)$(INCLUDEDIR)/tui/
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' \
	    -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' libzsys.pc.in \
	    > $(DESTDIR)$(LIBDIR)/pkgconfig/libzsys.pc
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(LIBDIR)|g' \
	    -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' tui/libtui.pc.in \
	    > $(DESTDIR)$(LIBDIR)/pkgconfig/libtui.pc

# Open XL 2.2 compiler listings: -mzos-listing=json writes the JSON
# intermediate, and ibm-clang-listing-formatter renders object code plus
# pseudo assembly into build/listing/*.lst.
listing:
	@mkdir -p $(LISTDIR)
	@for f in $(LISTSRCS); do \
	    b=`basename $$f .c`; \
	    $(CC) $(CFLAGS) $(CPPFLAGS) -Isrc \
	        -mzos-listing=json -mzos-listing-file-name=$(LISTDIR)/$$b.json \
	        -c $$f -o $(LISTDIR)/$$b.o || exit 1; \
	    $(LISTFMT) -o $(LISTDIR)/$$b.lst $(LISTDIR)/$$b.json || exit 1; \
	    echo "$(LISTDIR)/$$b.lst"; \
	done

clean:
	rm -rf $(LISTDIR)
	rm -f ztop libzsys.a libtui.a src/ztop.o $(ZSYS_COBJ) $(ZSYS_AOBJ) $(TUI_OBJ) tests/test_vsm tests/test_sys tests/test_mdb tests/test_jes tui/test_tui tui/demo

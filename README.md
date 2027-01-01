# ztop

![ztop in the JOBS section: sections menu, JES2 job table with its
action bar, and the detail pane](docs/ztop-jobs.png)

`ztop 0.4` on OS/390 29.00 in the JOBS section: the left menu lists the
sections, the middle pane is the JES2 job table with the keys that act on
the selected row above it, and the right pane describes the job under the
cursor -- here a held TSO job, with its class, priority and spool use.

What z/OS has where from a z/OS UNIX shell over SSH: storage by subpool,
the system's identity, and one line per address space.

```text
area csa: used 71018616 free 526216 mapped 71544832 blocks 327 unallocated 194879488 total 266424320 use 27%
 sp key   blks       used       free     mapped    largest           address
227   0     29    1607848      59224    1667072     335872 00B53000-17CF9000
228   0     54    2149808      74320    2224128     823296 00B3F000-17CFE000
231   0     78    3358584      65672    3424256    1077248 00B54000-17CE8000
241   0    166   63902376     327000   64229376   26689536 00B38000-17D00000
unallocated 194879488 bytes in 5 blocks, largest 191475712 regions 00800000+0039C000, 08287000+0FA79000

system CBT  host CBT  os OS/390 29.00  machine 3932  address spaces 105/355

asid job          ascb
   1 *MASTER* 00FD7400
   2 PCAUTH   00FC7780
   3 RASP     00FC7600
```

Storage comes from `VSMLIST`, the interface z/OS offers for exactly this.
It is an assembler macro with no C equivalent, so `src/zvslist.S` issues it
and `src/vsm.c` parses the answer.  That needs no APF bit: the default
`LINKAGE=SYSTEM` path runs in problem state.

The system name and the address spaces come from the CVT and the ASVT,
read directly as documented programming interfaces (`src/sys.c`): no
service, no authorization.

`tui/` is the screen library: a cell buffer with a diffing flush, a
message loop shaped like Bubble Tea (model, update, view, ticks) and
widgets for a viewport, a table, tabs, a text input and a status line.
`src/ztop.c` is one user of it, not part of it.

## Build

z/OS for the real binary, with IBM Open XL in the path and standalone
[`libzsys`](https://github.com/skurtz97/libzsys) installed (default
`LIBZSYS=$(HOME)/.local`):

```sh
make tag                            # once after git checkout: tag the ASCII sources
make LIBZSYS="$HOME/.local"         # 64-bit ASCII, links against libzsys.so/libzsys.x
make auth                           # extattr +ap ./ztop (APF + program control)
make install                        # install to $(DESTDIR)$(PREFIX)/sbin/ztop with extattr +ap
LIBPATH="$HOME/.local/lib" make check
make leakcheck                      # every mode under the LE storage and heap checks
make listing                        # Open XL 2.2 formatted listings in build/listing/
```

`PREFIX` defaults to `/usr/local`, so `make install` installs to
`/usr/local/sbin/ztop` and applies `extattr +ap`.  On z/OS UNIX, `extattr +a`
is honored only on a file system mounted without `NOSETUID` (home directories
are commonly mounted `NOSETUID`, whereas `/usr/local` is not).

`make tag` matters because git leaves the files untagged, and the z/OS
tools then read ASCII as EBCDIC: make spins on the Makefile, `sh` rejects
the test script.

The parser and the screen library are plain C, and clang on Linux
compiles them for the sanitizer run (ASan/UBSan) between z/OS runs.  That
build is a development aid, not a platform: it says nothing about
behaviour, and `make test` there proves the C compiles and the parsers
handle their synthetic bytes.

```sh
make test TESTCC=cc     # synthetic VSMLIST bytes and library buffers
make demo TESTCC=cc     # the library on its own
```

## Use

```text
ztop                    full-screen view when stdout is a terminal,
                        else one-shot CSA
ztop -a sqa             SQA, -a lsqa, -a pvt
ztop -a csa,pvt         several areas
ztop -s                 system, IPL, real storage, address-space count
ztop -j                 one line per address space
ztop -p                 auxiliary storage and page data sets
ztop -x                 dump the raw VSMLIST work and data areas
ztop -d [seconds]       interactive, 10 s refresh (1..60)
ztop -d -c              the same, with the MCS console (LOG view)
```

With a terminal and no report option, `ztop` starts the full-screen view.
Anything that selects a report (`-a`, `-s`, `-j`, `-x`) or pipes the output
gets the one-shot text instead, suitable for `grep` and for a shell
prompt.  The screen is three panes: the left lists the sections of the
system, the middle the objects in the selected section -- subpools,
address spaces, processes, data sets, console lines -- and the right
describes the object under the cursor.  The left pane is a menu: each row
carries its short code, and typing the code selects it (`1` STORAGE, then
`1a`..`1d` for its areas).  STORAGE folds open into its four
areas; it is the only section with children so far.  Below 100 columns
the detail pane gives way to a popup on `Enter`.

| section | |
| --- | --- |
| STORAGE | the four areas, anything allocated and free in each |
| CSA, SQA, LSQA, PVT | one subpool table per area; the private area folds by owning TCB |
| SYSTEM | system and host, IPL date and time, real storage, address spaces |
| ADDR SPACES | active MVS address spaces from ASVT/ASCB (`3` / `:as` / `:da`) |
| JOBS | JES2 jobs (`SSI 80`), job spool DDs (`STATDLST`), spool browser (`SDSB`), and hold/release/cancel/purge (`SSI 85`) (`4` / `:jobs` / `:st`) |
| PAGING | auxiliary storage flags and the page data sets from ASMVT (`:page` / `:paging`) |
| PROCESSES | PID, PPID, UID, state and CPU time per process, from `w_getpsent` (`:ps`) |
| FILE SYSTEMS | mount point, type, size, free space and read-only, from `w_getmntent` and `statvfs` (`:fs`) |
| CONSOLE | live operator console (`MCSOPER`/`MCSOPMSG`) and MVS commands (`MGCRE`), needs APF (`5` / `:log` / `:console`) |
| SUBSYSTEMS | MVS subsystems from the CVT/JESCT/SSCT chain (`7` / `:subsys` / `:ssi`) |
| ONLINE USERS | online TSO and USS users: user, type, terminal, host and ASID (`6` / `:users` / `:who` / `:tso`) |
| APF LIST | APF-authorized libraries from `CSVAPF REQUEST=LIST` (`8` / `:apf`) |
| LINKLIST | the active LNKLST concatenation from the LLT (`9` / `:lnk` / `:linklist`) |
| SYMBOLS | static system symbols from the SYMBT (`:sym` / `:symbols`) |
| TCB TREE | one address space's TCB tree from ASCB/ASXB (`:tcb` / `:tcbs`, or `T` from PVT) |

Every panel shows an inline action bar at the top of its table listing its active keys.

| key | |
| --- | --- |
| `1`..`9` | jump to section and focus its table (`1` STORAGE, `2` SYSTEM, `3` ADDR SPACES, `4` JOBS, `5` CONSOLE, `6` ONLINE USERS, `7` SUBSYSTEMS, `8` APF LIST, `9` LINKLIST); SYMBOLS, TCB TREE, PROCESSES, FILE SYSTEMS and PAGING carry no digit, so reach them with `:` or `[`/`]` in the left menu |
| `a`..`d` | when STORAGE is open and focused: its areas (`1a` CSA, `1b` SQA, `1c` LSQA, `1d` PVT) |
| `TAB`, `Shift-TAB`, `Left`/`Right` | move between the panes |
| `[`, `]`, `Up`/`Down` in the left menu, wheel | previous / next row; the menu scrolls to keep it in sight |
| `Enter` | open/fold STORAGE, drill into JOBS DDs or browse a spool file, or open details |
| `?` / `s` | in `JOBS`: open selected job's spool DDs (or browse DD); in `ADDR SPACES`: open spool DDs if JES2 job |
| `h`, `a`, `c`, `p` | in `JOBS`: direct SDSF row actions -- hold, release, cancel, purge (`[y/N]` confirm) |
| `c` | in `ADDR SPACES`: cancel selected address space via console (`[y/N]` confirm); in `ONLINE USERS`: cancel the session |
| `i` | issue the matching MVS display for the row and show the reply (`D A`, `D TS`, `D OMVS,U=`, `D SSI`, `D PROG,APF`, `D PROG,LNKLST`, `D SYMBOLS`, `D OMVS,F`) |
| `K`, `X` | in `PROCESSES`: send `SIGTERM` or `SIGKILL` to selected PID (`[y/N]` confirm) |
| `x` | optional line-command prompt bar on actionable panels |
| `P` | pause/resume refresh |
| `r` | collect now |
| `+`/`-` | refresh 1..60 s |
| `j`/`k`, arrows, `PgUp`/`PgDn`, `g`/`G` | move and scroll the selected list |
| wheel, click a row | scroll, select a row |
| `s`, `S` | in STORAGE / ADDR SPACES: next sort column, reverse it |
| `t` | in PVT: fold subpools by owning TCB |
| `o`, `O` | in `JOBS`: next sort column, reverse it |
| `T` | in `PVT`: jump to the TCB tree; in `PROCESSES`: tree view |
| `e`, `E`, `Space` | in `TCB TREE` and `PROCESSES`: toggle and expand |
| `/` | filter the table (`Enter` keeps it, `ESC` clears it), or issue an MVS command in `CONSOLE` |
| `:` | focus the command line: `csa` `sqa` `lsqa` `pvt` `sys` `as` (`da`) `jobs` (`st`/`spool`) `page` `ps` `fs` `log` `subsys` (`ssi`) `apf` `lnk` (`linklist`) `sym` (`symbols`) `users` (`who`/`tso`) `tcb` (`tcbs`) `sort <col>` `filter <text>` `interval <s>` `refresh` `fold` `pause` `cmd <mvs>` (`/<mvs>`) `kill [sig]` `hold` `release` `cancel` `purge` `help` `quit` |
| `H` / `?` | help (`H` everywhere; `?` on views other than `JOBS`/`ADDR SPACES`) |
| `q` | quit |

Each table remembers its own selection and scroll position, so switching
sections does not lose your place; a filter survives a section switch, and
`ESC` on the filter line removes it.  The status line shows the subpool or
address space under the cursor.  The command line is always the last row:
`:` puts the cursor in it, `Enter` runs the command and gives the keys back
to the panes, and the text stays there until the next command.  `Tab`
completes the name it can, and the row above the line lists what the name
could still become, or the one match's argument and help, or the reason
the last command did nothing; a unique match also shows the rest of its
name greyed where the cursor would leave it.  The design,
including why the data sources are what they are, is in
[DESIGN.md](DESIGN.md); the coding standards are in
[STANDARDS.md](STANDARDS.md).

## What it is not

A snapshot, not an accounting tool: no history, no per-job attribution, no
SMF.  CSA and the private area have a total because `VSMLIST` returns
their unallocated holes as well; SQA and LSQA do not, so those views show
used/free/mapped and no percentage.  The jobs view does not show CPU time:
`ASCBEJST` does not advance while a process burns CPU (measured), so a
column built on it would lie.

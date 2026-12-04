# libzsys

Standalone C23 + HLASM library for collecting z/OS system, hardware, virtual/real storage, USS, JES2 spool, and EMCS console data.

## Modules

Include the umbrella header `<zsys/zsys.h>` (or individual module headers) and link `-lzsys`:

| Header | Privilege | What it reads |
|---|---|---|
| `sys.h` | Problem state | `CVT`, `ECVT`, `SMCA`, `ASVT`/`ASCB`, `CSD`, `PCCA`, `RCE`, `IPA`, `ASMVT`, `SSCT` subsystems, `LLT` LNKLST, `SYMBT` symbols, `CSVAPF` APF list |
| `vsm.h` | Problem state | `VSMLIST` parser for CSA, SQA, LSQA, PVT subpools and unallocated regions |
| `uss.h` | Problem state | z/OS UNIX processes (`w_getpsent`), mounted file systems (`w_getmntent`/`statvfs`), logged-in users (`utmpx`) |
| `jes.h` / `zssi.h` | Problem state | JES2 jobs (`SSI 80`), spool DDs (`SVC 99` SDSB), spool text reader, job actions (`SSI 85` hold/release/cancel/purge), `CSVAPF REQUEST=LIST` |
| `mdb.h` | Portable | IEAVM105 Message Data Block (MDB) multi-line WTO & timestamp (`MDBGTIMH`) parser |
| `zmcs.h` | APF (`extattr +a`) | Reentrant EMCS console (`MCSOPER`, `MCSOPMSG`, `MGCRE`) guarded by `TESTAUTH FCTN=1` |

## Quickstart

```c
#include <stdio.h>
#include "zsys.h"

int main(void) {
    zsys_caps caps;
    zsys z;

    zsys_get_caps(&caps);
    printf("libzsys %s (zos=%d)\n", caps.version, caps.is_zos);
    if (zsys_read(&z))
        printf("%s %s (%s, %u CPUs online, %d/%u ASIDs)\n",
               z.sysname, z.cpu_type, zsys_model_name(z.cpu_type),
               z.cpus_online, z.njobs, z.slots);
    return 0;
}
```

## Build & Install (z/OS)

```sh
make libs
make install-libs PREFIX=/usr/local
# Link with: ibm-clang -std=c23 -I/usr/local/include/zsys app.c -L/usr/local/lib -lzsys
# Or: pkg-config --cflags --libs libzsys
```

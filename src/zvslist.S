* zvslist.s -- ask VSM what is allocated in one common area.
*
* VSMLIST has no C entry point and is a macro, so this is the only part
* of the project that has to be assembler.  Called from C as
* zvslist(&req) with plain OS linkage: R1 points at a one-word list
* holding the address of the request block.
*
*   struct zreq { unsigned long long save[18]; int area; unsigned len;
*                 unsigned wk; int rc; int space;
*                 unsigned long long ret; unsigned long long regs[12];}
*
* area 1 CSA, 2 SQA, 3 LSQA, 4 private; space 1 FREE (allocated storage
* and the free space inside it), 2 UNALLOC (holes in CSA or the private
* area).  len is the work area length; rc receives the service's own
* return code (0 complete, 4 "ask again", else an error).  save is the
* save area the macro wants, and R13 stays the caller's save area: this
* stub never repoints it.
*
* Returns 0 if the service was called, -1 for an unknown area or a
* request block AMODE 31 cannot reach.
*
* ret and regs are where the caller's R14 and R2-R12 are kept, 8 bytes
* each.  The OS linkage save area is 18 fullwords of 4-byte slots, so a
* callee in a 64-bit program cannot leave 64-bit registers in the
* caller's: registers above 2 GB come back truncated, and the caller is
* entitled to its non-volatile registers exactly as it left them.
*
* This is a 64-bit program and every C object is above 2 GB unless it
* came from __malloc31, but VSMLIST cannot be issued in AMODE 64 at all
* -- z/OS MVS Authorized Assembler Services Reference SET-WTO, VSMLIST,
* "Environment", AMODE: "24- or 31-bit.  All addresses must be 31-bit
* addresses", and Table 3, "Can be issued in 64-bit AMODE: No".  So:
*
*  - The parameter word is read with two plain fullword loads, the high
*    half for the test and the low one for the address, and a block
*    above 2 GB is refused with rc 12: the high half of a GPR is not
*    cleared when a 64-bit mode program hands one to a 31-bit service
*    (z/OS MVS Programming: Extended Addressability Guide, "Linkage
*    conventions"), so a truncated address would point at other storage
*    and the 0C4 would arrive somewhere else entirely.  Measured on CBT
*    2026-12-01: LLGT of that slot returns the high fullword, 0, not
*    the address, so it cannot be used to find the high half; L 0,0(1)
*    and L 15,4(1) can.
*  - SAM31 runs the body in AMODE 31 and SAM64 comes back, which is the
*    documented way to call a service that is not 64-bit capable (same
*    book, "Using a memory object", under "Using a macro that is not
*    64-bit addressable").  The CSECT is RMODE 24 because the
*    instruction after SAM31 is already fetched in 31-bit mode and has
*    to be below 16 MB.
*  - The save area and everything the macro touches are in the caller's
*    block, below the bar: in an XPLINK load module an assembler CSECT
*    is read-only, and the first store into it takes a 0C4.
*
* No address constant is loaded into the base register: in an XPLINK
* load module the binder turns =A(zvslist) into a function descriptor
* and the loader fills it with an address that is not this CSECT, so
* every literal and branch went to the wrong place.  BALR alone sets a
* base the assembler can use.
*
* VSMLIST writes its control block into the first 32 bytes of the work
* area and needs the register operand in doubled parentheses: with
* WKAREA=((4),5) the macro generates "LA 15,5" and stores the length
* at address 12, but with WKAREA=((4),(5)) it stores R5.
*
* The return code at work+0 is the service's own state: it must be zero
* before the first call, and left alone for the continuation calls.
* The C side clears it once, before the loop; the stub must not.
*
* The offsets below are shared with src/ztop.c and checked there.
         SYSSTATE AMODE64=NO,ARCHLVL=2,OSREL=ZOSV1R6
zvslist  CSECT
zvslist  AMODE 64
zvslist  RMODE 24
         LR    0,12                  the caller's R12, before BALR
         BALR  12,0                  the base, and only now: BALR puts
         USING *,12                  its own address in R12
         L     15,4(1)               the request block, low half
         LTR   15,15
         BZ    NULLREQ               nothing to fill in
         CG    15,=XL8'0000000080000000'
         BC    10,ABOVE              2 GB or above: AMODE 31 cannot
         STMG  14,14,168(15)         the caller's return address
         STMG  2,13,176(15)          its R2..R13, 8 bytes each
         STG   0,256(15)             R12's slot: the caller's, not BALR's
         ST    13,0(,15)             back chain for the service
         SLR   0,0
         ST    0,8(,15)              no forward chain
         LR    11,15                 R11: the block, AMODE 31 only
         LR    13,15                 R13: save[0], the service's own
         SAM31                       AMODE 31 from the next instruction
BODY     DS    0H
         L     3,144(11)             area
         L     5,148(11)             work area length
         L     4,152(11)             work area address
         L     6,160(11)             space: 1 FREE, 2 UNALLOC
         LHI   15,-1
         ST    15,156(11)            unknown area until proven
         CHI   3,1                   the area codes are small
         BE    CSA
         CHI   3,2
         BE    SQA
         CHI   3,3
         BE    LSQA
         CHI   3,4
         BE    PVT
         B     DONE
CSA      CHI   6,1
         BE    CSAF
         CHI   6,2
         BE    CSAU
CSAF     VSMLIST SP=CSA,SPACE=FREE,WKAREA=((4),(5))
         B     DONE
CSAU     VSMLIST SP=CSA,SPACE=UNALLOC,WKAREA=((4),(5))
         B     DONE
SQA      VSMLIST SP=SQA,SPACE=FREE,WKAREA=((4),(5))
         B     DONE
LSQA     VSMLIST SP=LSQA,SPACE=FREE,WKAREA=((4),(5))
         B     DONE
PVT      CHI   6,1
         BE    PVTF
         CHI   6,2
         BE    PVTU
PVTF     VSMLIST SP=PVT,SPACE=FREE,WKAREA=((4),(5))
         B     DONE
PVTU     VSMLIST SP=PVT,SPACE=UNALLOC,WKAREA=((4),(5))
DONE     L     4,152(11)             work area
         L     15,0(4)               service return code
         ST    15,156(11)
         SR    15,15
OUT      SAM64                       back to AMODE 64
* The service puts R2-R12 back with 32-bit loads: their low halves are
* what this stub set, their high halves are the service's leftovers
* (0x50 in the high half of a block at 0x17D12048, measured on CBT
* 2026-12-01).  LLGTR keeps the low 31 bits and clears the rest.
         LLGTR 11,11                 the block, zero above bit 31
         LG    13,264(11)             its R13, while R11 is still base
         LG    14,168(11)             the caller's R14
         LMG   2,12,176(11)           its R2..R12, R11 goes last
         BR    14
ABOVE    LHI   0,12                 a pointer this module cannot use
         ST    0,156(15)
         LHI   15,-1
         BR    14
NULLREQ  LHI   15,-1                no request block
         BR    14
         LTORG
         END

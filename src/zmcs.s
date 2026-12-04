*
* zmcs -- the extended MCS console.  MCSOPER and MCSOPMSG both need
* supervisor state (SA22-7614 "Environment": supervisor state, any PSW
* key) and MCSOPMSG also wants access-register mode.
*
* The caller fills a zmcs_req (src/zmcs.h) and calls zmcs() with it.
* The offsets below are that block, without autolinkage's alignment:
* every address in it is a 31-bit address in a 4-byte field, and the C
* side refuses an object above 2 GB rather than truncating it.
*
* Module rule: MODESET and MCSOPER build their control blocks here and
* store into them at run time, so this CSECT must not be written to by
* anything else; an assembler CSECT linked into an XPLINK program
* object is read-only and a store into the text is a 0C4.
*
* The program is 64-bit, so the entry is AMODE 64 and the body runs in
* AMODE 31: MCSOPER and MCSOPMSG are not 64-bit AMODE services, and the
* copy out of the console's data space uses the access-register form of
* MVC, which needs 31-bit L-type addressing for our own space.  SAM31
* and SAM64 switch, and the return address lives in the request block,
* because the caller's save area has 4-byte slots: a 64-bit callee
* cannot leave its caller's registers there (see src/zvslist.S, where
* the same rule is measured).
*
* The caller's R12 is taken before BALR, which would otherwise leave
* the stub's own base in it: measured on CBT, 2026-12-01 in the VSMLIST
* stub, whose C caller got the stub address back for its arena pointer.
*
         SYSSTATE AMODE64=NO,ARCHLVL=2,OSREL=ZOSV1R6
zmcs     CSECT
zmcs     AMODE 64
zmcs     RMODE 24
*
*
* Request block offsets (src/zmcs.h).
ZR_OP    EQU   0                   int op
ZR_NAME  EQU   4                   char *name
ZR_CONS  EQU   8                   unsigned *consid, out
ZR_BUF   EQU   12                  char *buf
ZR_LEN   EQU   16                  int *len, in capacity, out count
ZR_RC    EQU   20                  int rc
ZR_RSN   EQU   24                  int rsn
ZR_ECB   EQU   28                  unsigned char ecb[4], MSGECB
ZR_ALET  EQU   32                  unsigned alet, out, MCSCSAA
ZR_SAVE  EQU   40                  save area, 18 fullwords
ZR_RET   EQU   184                 unsigned long long ret, R14, 64 bits
ZR_REGS  EQU   192                 unsigned long long regs[12], R2..R13
ZR_CSA   EQU   288                 unsigned csa, out, MCSCSA
ZR_PL    EQU   296                 256-byte MF=(E) macro parm list
*
* Operations (enum zmcs_op).
ZOP_ACT  EQU   0
ZOP_GET  EQU   1
ZOP_DEA  EQU   2
ZOP_CMD  EQU   3
*
         LGR   R0,R12              all 64 bits of caller's R12
         BALR  R12,R0              the base, and only now: BALR puts
         USING *,R12                its own address in R12
         LG    R15,0(R1)           R15 = request block (64-bit addr)
         LTGR  R15,R15
         JZ    NOREG               a null request block
         SRLG  R1,R15,31           bits 0..32 must be zero (< 2 GB)
         LTGR  R1,R1
         JNZ   ABOVE
         STMG  R14,R14,ZR_RET(R15) the caller's return address
         STMG  R2,R13,ZR_REGS(R15) its R2..R13, 8 bytes each
         STG   R0,ZR_REGS+80(R15)  R12's slot: caller's 64-bit R12
         LGR   R2,R15              R2 = block (< 2 GB)
         LA    R10,ZR_SAVE(,R2)    72-byte 31-bit save area in block
         SLR   R0,R0
         ST    R0,4(,R10)          terminate 31-bit back-chain
         ST    R0,8(,R10)          terminate 31-bit fwd-chain
         LR    R13,R10
         SAM31                     AMODE 31 from the next instruction
BODY     DS    0H
         LAE   R12,R0(R0,R12)      AR12 = 0: our own storage
         LAE   R11,R0(R0,R2)       AR11 = 0 too
         L     R3,ZR_OP(,R11)
         CHI   R3,ZOP_ACT
         BE    CHKAUTH
         CHI   R3,ZOP_GET
         BE    CHKAUTH
         CHI   R3,ZOP_DEA
         BE    CHKAUTH
         CHI   R3,ZOP_CMD
         BE    CHKAUTH
         LA    R3,4               unknown request
         B     BACK
*
* Check APF authorization before MODESET so an unauthorized run (no
* extattr +a, or on a NOSETUID filesystem) returns rc 12 instead of
* abending S047 (SA23-1375 TESTAUTH: AMODE 31, primary, R2..R13 kept).
*
CHKAUTH  DS    0H
         TESTAUTH FCTN=1
         LTR   R15,R15
         BNZ   NORIGHTS
         CHI   R3,ZOP_ACT
         BE    DOACT
         CHI   R3,ZOP_GET
         BE    DOGET
         CHI   R3,ZOP_DEA
         BE    DODEACT
         B     DOCMD
*
* ACTIVATE, in primary space mode: MCSOPER does not need AR mode.
* MCSCSA and MCSCSAA are output areas: the service writes the address
* of the console status area and its ALET there.  QLIMIT bounds the
* queue, so a console left open cannot grow until storage runs out.
*
DOACT    DS    0H
         MODESET MODE=SUP
         LTR   R15,R15
         BNZ   NORIGHTS
         L     R5,ZR_NAME(,R11)   NAME and TERMNAME
         L     R6,ZR_CONS(,R11)   CONSID, out
         LA    R4,ZR_CSA(,R11)    MCSCSA output field address
         LA    R3,ZR_ALET(,R11)   MCSCSAA output field address
         LA    R10,ZR_PL(,R11)    reentrant MF=(E) plist below 2 GB
         MCSOPER REQUEST=ACTIVATE,                                     X
               NAME=(R5),                                              X
               TERMNAME=(R5),                                          X
               OPERPARM=OPERP,                                         X
               MSGDLVRY=FIFO,                                          X
               MSGECB=ZR_ECB(,R11),                                    X
               MCSCSA=(R4),                                            X
               MCSCSAA=(R3),                                           X
               CONSID=(R6),                                            X
               QLIMIT=QLIMVAL,                                         X
               RTNCODE=ZR_RC(,R11),                                    X
               RSNCODE=ZR_RSN(,R11),                                   X
               MF=(E,(R10),COMPLETE)
         MODESET MODE=PROB
         B     BACKRC
*
* GETMSG.  The service wants AR mode and hands back the MDB address in
* R1 with its ALET in AR1.  The MDB lies in the console's data space,
* so it is copied out here, still in AR mode.  RC 8 is "nothing
* queued", the steady state.
*
DOGET    DS    0H
         SAC   0                   primary mode for MODESET
         MODESET MODE=SUP
         LTR   R15,R15
         BNZ   NORIGHTS
         LAM   R0,R15,ZEROARS      zero all ARs before entering AR mode
         SAC   512                 AR mode for MCSOPMSG
         SYSSTATE ASCENV=AR
         L     R6,ZR_CONS(,R11)
         LA    R10,ZR_PL(,R11)     AR10 = 0, plist below 2 GB
         MCSOPMSG REQUEST=GETMSG,                                      X
               CONSID=(R6),                                            X
               RTNCODE=ZR_RC(,R11),                                    X
               RSNCODE=ZR_RSN(,R11),                                   X
               MF=(E,(R10),COMPLETE)
         CHI   R15,0
         BE    DOCOPY
         CHI   R15,ZMCS_RC_QUEUED
         BNE   GETEND
DOCOPY   DS    0H
         LAE   R8,0(R0,R1)         R8 = MDB, AR8 = the MDB's ALET
         LLGH  R4,0(,R8)          MDBLEN, unsigned 16-bit length
         L     R7,ZR_LEN(,R11)    R7 -> caller's int mdb_len (AR7 = 0)
         L     R5,0(,R7)          capacity the caller offered
         CR    R4,R5
         BNH   COPYOK
         LR    R4,R5              clip
COPYOK   DS    0H
         ST    R4,0(,R7)          length copied into *len
         L     R3,ZR_BUF(,R11)    R3 -> caller's mdb buffer (AR3 = 0)
         LTR   R4,R4
         BZ    GETEND
CLOOP    DS    0H
         MVC   0(1,R3),0(R8)
         LA    R3,1(,R3)
         LA    R8,1(,R8)
         BCT   R4,CLOOP
GETEND   DS    0H
         SAC   0                   primary mode for MODESET
         SYSSTATE ASCENV=P
         MODESET MODE=PROB
         B     BACKRC
*
* DEACTIVATE: hand the console id back.
*
DODEACT  DS    0H
         MODESET MODE=SUP
         LTR   R15,R15
         BNZ   NORIGHTS
         L     R6,ZR_CONS(,R11)
         LA    R10,ZR_PL(,R11)    reentrant MF=(E) plist below 2 GB
         MCSOPER REQUEST=DEACTIVATE,                                   X
               CONSID=(R6),                                            X
               RTNCODE=ZR_RC(,R11),                                    X
               RSNCODE=ZR_RSN(,R11),                                   X
               MF=(E,(R10),COMPLETE)
         MODESET MODE=PROB
         B     BACKRC
*
* CMD: issue an MVS operator command via MGCRE (SA23-1374 ch. 11).
* ZR_BUF points to a 2-byte length + up to 126 bytes of command text;
* ZR_CONS points to the 4-byte active console ID (loaded by value into
* R6, as MGCRE CONSID=(reg) takes the 4-byte ID itself).
*
DOCMD    DS    0H
         MODESET MODE=SUP
         LTR   R15,R15
         BNZ   NORIGHTS
         L     R5,ZR_BUF(,R11)     R5 -> 2-byte len + command text
         L     R6,ZR_CONS(,R11)    R6 -> 4-byte console ID
         L     R6,0(,R6)           R6 = 4-byte console ID value
         LA    R10,ZR_PL(,R11)     reentrant MF=(E) plist below 2 GB
         MVC   0(MGCRELEN,R10),MGCREL
         MGCRE TEXT=(R5),                                              X
               CONSID=(R6),                                            X
               MF=(E,(R10))
         SLR   R0,R0               MGCRE has no RC (R15 is work reg)
         ST    R0,ZR_RC(,R11)
         ST    R0,ZR_RSN(,R11)
         MODESET MODE=PROB
         B     BACKRC
*
* Returns.  NORIGHTS is a TESTAUTH or MODESET refusal: ZR_RC = 12,
* ZR_RSN = the service return code (4 from TESTAUTH when not APF).
*
NORIGHTS DS    0H
         ST    R15,ZR_RSN(,R11)   TESTAUTH / MODESET return code
         LA    R3,12
         ST    R3,ZR_RC(,R11)
         B     BACK
BADREQ   DS    0H
         LA    R3,4
         B     BACK
NOREG    DS    0H
ABOVE    DS    0H
         LGR   R12,R0             restore caller's 64-bit R12
         LGHI  R15,4              null or >= 2 GB block
         BR    R14
BACKRC   DS    0H
         L     R3,ZR_RC(,R11)
BACK     DS    0H
         LR    R15,R3             the return code, where OS wants it
         SAM64                     AMODE 64 from the next instruction
         LGFR  R15,R15            sign-extend 32-bit rc to 64 bits
         LLGTR R13,R13            the service may leave junk up there
         LGR   R2,R13             R13 is still the save area: the block
         AGHI  R2,-ZR_SAVE          is ZR_SAVE bytes below it
         LG    R12,ZR_REGS+80(R2) R12: the caller's, not BALR's
         LG    R14,ZR_RET(R2)     where to return, 64 bits
         LG    R13,ZR_REGS+88(R2) its R13
         LMG   R2,R11,ZR_REGS(R2)  the rest; R2 is the base until here
         BR    R14
*
* Constants (read-only).
* OPERP: MCSOPPRM (IEZVG111, 68 bytes = X'44', iead300_v3r2 Table 607).
* Requests ROUTCODE=ALL, MLEVEL=ALL, MSCOPE=*ALL, HARDCOPY (MCSOHDCY),
* AUTO=YES, INTIDS=YES, UNKNIDS=YES, MONITOR=(JOBNAMES,SESS) so the full
* real system log (hardcopy message set) streams through EMCS; MCSOVRDY
* applies these attributes while MCSOBYPN preserves RACF MVS.MCSOPER.*.
OPERP    DS    0F
         DC    H'4'                +0  MCSOSTOR: 4 MB data space
         DC    X'4000'             +2  MCSOAUTH: MCSOAALL
         DC    X'E000'             +4  MCSOMFRM: TIME|SYSNAME|JOBNAME
         DC    X'0200'             +6  MCSOMLVL: MCSOMLAL (ALL)
         DC    X'A000'             +8  MCSOMSGT: MCSOMTJN|MCSOMTSS
         DC    X'80'               +10 MCSORCFL: MCSORCAL (ALL)
         DC    XL16'00'            +11 MCSORTCD
         DC    X'80'               +27 MCSOLOGC: MCSOLOGS
         DC    X'00'               +28 MCSORSV3
         DC    X'80'               +29 MCSODOM:  MCSODOMN
         DC    CL8'        '       +30 MCSOKEY
         DC    CL8'        '       +38 MCSOCSNM
         DC    CL8'        '       +46 MCSOALGP
         DC    X'80'               +54 MCSOMSFG: MCSOSALL (*ALL)
         DC    X'00'               +55 reserved
         DC    A(0)                +56 MCSOMSPT
         DC    X'2A'               +60 MCSOMISC: AUTY|HDCY|INTY
         DC    X'84'               +61 MCSOFLAG: MCSOVRDY|MCSOBYPN
         DC    X'80'               +62 MCSOMSC2: MCSOUNKY
         DC    XL5'00'             +63 reserved (total 68 = X'44')
ZEROARS  DC    16F'0'              zero access registers for LAM
MGCREL   MGCRE MF=L
MGCRELEN EQU   *-MGCREL
QLIMVAL  DC    F'2000'             messages the console may queue
ZMCS_RC_QUEUED EQU 4               message returned, queueing suspended
*
* Registers, by name, so a number is never read as a register.
R0       EQU   0
R1       EQU   1
R2       EQU   2
R3       EQU   3
R4       EQU   4
R5       EQU   5
R6       EQU   6
R7       EQU   7
R8       EQU   8
R9       EQU   9
R10      EQU   10
R11      EQU   11
R12      EQU   12
R13      EQU   13
R14      EQU   14
R15      EQU   15
         END

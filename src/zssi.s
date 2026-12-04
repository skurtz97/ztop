*
* zssi -- problem-state AMODE 31 trampoline for JES2 SSI (IEFSSREQ) and
* dynamic allocation (DYNALLOC / SVC 99).
*
* Entered in AMODE 64 with R1 -> pointer to zssi_req (below 2 GB).
* Switches to AMODE 31 with SAM31, invokes the service, and returns in
* AMODE 64 with SAM64.  Reentrant: never writes into this CSECT.
*
         SYSSTATE AMODE64=NO,ARCHLVL=2,OSREL=ZOSV1R6
zssi     CSECT
zssi     AMODE 64
zssi     RMODE 24
*
* Request block offsets (src/zssi.h).
ZS_OP    EQU   0                   int op
ZS_PTR   EQU   4                   unsigned ptr (SSOB / S99RB / work)
ZS_ACT   EQU   8                   int act (HOLD/RELEASE/PURGE/CAN)
ZS_JID   EQU   12                  char jobid[8]
ZS_RC    EQU   20                  int rc (R15)
ZS_SSRC  EQU   24                  int ssob_rc (SSOBRETN)
ZS_RSN   EQU   28                  int rsn (SSJMRETN)
ZS_RBP   EQU   32                  unsigned rbptr (bit 0 = 1)
ZS_SAVE  EQU   40                  save area, 18 fullwords
ZS_RET   EQU   184                 caller's 64-bit R14
ZS_REGS  EQU   192                 caller's 64-bit R2..R13
*
* Operations (enum zssi_op).
ZOP_REQ  EQU   0                   IEFSSREQ
ZOP_MOD  EQU   1                   SSI 85 IAZSSJM
ZOP_DYN  EQU   2                   DYNALLOC (SVC 99)
ZOP_APF  EQU   3                   CSVAPF REQUEST=LIST
*
* Layout inside the 2048-byte work buffer at ZS_PTR for ZOP_MOD:
*   +0   SSOB (28 bytes, padded to 32)
*   +32  SSIB (36 bytes, padded to 40 -> +72)
*   +72  SSJM (SSJMSIZE bytes)
MOD_SSOB EQU   0
MOD_SSIB EQU   32
MOD_SSJM EQU   72
*
         LGR   R0,R12              all 64 bits of caller's R12
         BALR  R12,R0
         USING *,R12
         LG    R15,0(R1)           R15 = zssi_req (64-bit addr)
         LTGR  R15,R15
         JZ    BADARG
         SRLG  R1,R15,31           bits 0..32 must be zero (< 2 GB)
         LTGR  R1,R1
         JNZ   BADARG
         STMG  R14,R14,ZS_RET(R15)
         STMG  R2,R13,ZS_REGS(R15)
         STG   R0,ZS_REGS+80(R15)  caller's 64-bit R12
         LGR   R2,R15
         LA    R10,ZS_SAVE(,R2)    31-bit save area in block
         SLR   R0,R0
         ST    R0,4(,R10)          terminate back-chain
         ST    R0,8(,R10)          terminate fwd-chain
         LR    R13,R10
         SAM31
         LR    R11,R2              R11 -> zssi_req (31-bit)
         L     R3,ZS_OP(,R11)
         CHI   R3,ZOP_REQ
         BE    DOREQ
         CHI   R3,ZOP_MOD
         BE    DOMOD
         CHI   R3,ZOP_DYN
         BE    DODYN
         CHI   R3,ZOP_APF
         BE    DOAPF
         LA    R15,4
         B     DONE
*
* ZOP_REQ: IEFSSREQ on caller-built 31-bit SSOB at ZS_PTR.
*
DOREQ    DS    0H
         L     R4,ZS_PTR(,R11)
         O     R4,HIBITS
         ST    R4,ZS_RBP(,R11)
         LA    R1,ZS_RBP(,R11)
         IEFSSREQ
         ST    R15,ZS_RC(,R11)
         B     DONE
*
* ZOP_DYN: DYNALLOC (SVC 99) on caller-built 31-bit S99RB at ZS_PTR.
*
DODYN    DS    0H
         L     R4,ZS_PTR(,R11)
         O     R4,HIBITS
         ST    R4,ZS_RBP(,R11)
         LA    R1,ZS_RBP(,R11)
         DYNALLOC
         ST    R15,ZS_RC(,R11)
         B     DONE
*
* ZOP_APF: CSVAPF REQUEST=LIST (problem state, no APF required).
* ZS_PTR = 31-bit answer area, ZS_ACT = answer length, ZS_RBP = 31-bit
* reentrant MF=(E) parameter list buffer below 2 GB.
*
DOAPF    DS    0H
         L     R4,ZS_PTR(,R11)
         L     R10,ZS_RBP(,R11)
         CSVAPF REQUEST=LIST,                                          X
               ANSAREA=(R4),                                           X
               ANSLEN=APFLEN,                                          X
               RETCODE=ZS_RC(R11),                                     X
               RSNCODE=ZS_RSN(R11),                                    X
               MF=(E,(R10),COMPLETE)
         B     DONE
*
* ZOP_MOD: Directed SSI 85 (IAZSSJM) to JES2 for one jobid, sync,
* followed by SSJMRSTG to release JES2 storage.
*
DOMOD    DS    0H
         L     R5,ZS_PTR(,R11)     R5 -> caller's zeroed work buffer
         LA    R6,MOD_SSOB(,R5)    R6 -> SSOB
         LA    R7,MOD_SSIB(,R5)    R7 -> SSIB
         LA    R8,MOD_SSJM(,R5)    R8 -> SSJM
         USING SSOB,R6
         USING SSIB,R7
         USING SSJM,R8
*
* Fill SSIB for directed call to JES2.
         MVC   SSIBID,=CL4'SSIB'
         LA    R0,SSIBSIZE
         STH   R0,SSIBLEN
         MVC   SSIBSSNM,=CL4'JES2'
*
* Fill SSOB for SSI 85.
         MVC   SSOBID,=CL4'SSOB'
         LA    R0,SSOBHSIZ
         STH   R0,SSOBLEN
         LA    R0,SSOBSSJM
         STH   R0,SSOBFUNC
         ST    R7,SSOBSSIB
         ST    R8,SSOBINDV
*
* Fill SSJM (IAZSSJM) for synchronous single-jobid action.
         MVC   SSJMEYE,=CL8'SSJMPL'
         LA    R0,SSJMSIZE
         STH   R0,SSJMLEN
         MVC   SSJMVRM,=AL2(SSJMVRMC)
         MVI   SSJMOPT1,SSJMPSYN   synchronous request
         L     R0,ZS_ACT(,R11)
         STC   R0,SSJMTYPE
         MVI   SSJMSEL1,SSJMSJBI   select by jobid
         MVC   SSJMJBIL(8),ZS_JID(R11)
         MVC   SSJMJBIH(8),ZS_JID(R11)
*
* Issue SSI 85 modify call.
         LR    R4,R6
         O     R4,HIBITS
         ST    R4,ZS_RBP(,R11)
         LA    R1,ZS_RBP(,R11)
         IEFSSREQ
         ST    R15,ZS_RC(,R11)
         L     R0,SSOBRETN
         ST    R0,ZS_SSRC(,R11)
         L     R0,SSJMRETN
         ST    R0,ZS_RSN(,R11)
*
* Release JES2 storage (SSJMRSTG) regardless of result.
         MVI   SSJMTYPE,SSJMRSTG
         LA    R1,ZS_RBP(,R11)
         IEFSSREQ
         L     R15,ZS_RC(,R11)
         DROP  R6,R7,R8
         B     DONE
*
BADARG   DS    0H
         LGR   R12,R0
         LGHI  R15,4
         BR    R14
DONE     DS    0H
         SAM64
         LGFR  R15,R15             sign-extend 32-bit rc to 64 bits
         LLGTR R13,R13
         LGR   R2,R13
         AGHI  R2,-ZS_SAVE
         LG    R12,ZS_REGS+80(R2)
         LG    R14,ZS_RET(R2)
         LG    R13,ZS_REGS+88(R2)
         LMG   R2,R11,ZS_REGS(R2)
         BR    R14
*
HIBITS   DC    X'80000000'
APFLEN   DC    F'65536'
         LTORG
*
* System DSECTs for IEFSSREQ and ZOP_MOD.
         CVT   DSECT=YES
         IEFJESCT
         IEFSSOBH
         IEFJSSIB
         IAZSSJM DSECT=YES
*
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

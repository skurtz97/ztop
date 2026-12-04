/**
 * @file jes.h
 * @brief JES2 job queue, spool dataset list, spool browse, and job actions.
 *
 * Uses documented problem-state MVS interfaces with no APF requirement:
 *   - SSI 80 (Extended Status, IAZSSST) for jobs and job spool DDs
 *   - SSI 85 (Job Modify, IAZSSJM) for hold, release, cancel, purge
 *   - SVC 99 (DYNALLOC with SUBSYS=JES2,ACTIVE=YES) + fopen for spool browse
 */
#ifndef ZTOP_JES_H
#define ZTOP_JES_H

#include <stddef.h>
#include <stdint.h>

#include "zssi.h"

enum {
    JES_MAX_JOBS = 256,
    JES_MAX_DDS = 128,
    JES_SPOOL_LINES = 512,
    JES_SPOOL_COLS = 160,
    JES_WORK_SIZE = 2048,
};

/** Scratch area below 2 GB for SSI 80 / SSI 85 / SVC 99 control blocks. */
typedef struct jes_work {
    alignas(8) zssi_req req;
    alignas(8) unsigned char buf[JES_WORK_SIZE];
} jes_work;

/** One JES2 job from SSI 80 STATJQTR + STATJ2TR. */
typedef struct jes_job {
    char name[9];
    char jobid[9];
    char owner[9];
    char sub_user[9];   /**< STTRSUBU (+248): submitting userid */
    char prog_name[21]; /**< STTRPNAM (+256): programmer name from JOB card */
    char cls[9];
    char sys[9];
    char mem[9];        /**< STTRMEM (+108): JES2 member */
    char phase[12];
    char rc[12];
    char type[5];
    char spool_pct[10]; /**< STTRSPUS (+152): percent spool utilization */
    char start_ts[20];  /**< execution start (STTRXTS) YYYY-MM-DD HH:MM:SS */
    char end_ts[20];    /**< execution end (STTRXTE) YYYY-MM-DD HH:MM:SS */
    char input_ts[20];  /**< reader/input start (STATJ2TR STJ2RTS) */
    unsigned int prio;  /**< STTRPRIO (+137): job priority */
    unsigned int qpos;  /**< STTRQPOS (+144): queue position */
    int spool_tg;       /**< STTRSPAC (+232): track groups (-1 = unknown) */
    bool held;
    bool dup_held;
} jes_job;

typedef struct jes_job_list {
    jes_job job[JES_MAX_JOBS];
    int njob;
    bool truncated;
    char err[96];
} jes_job_list;

/** One spool dataset (DD) of a job from SSI 80 STATSEVB. */
typedef struct jes_dd {
    char ddname[9];
    char stepname[9];
    char procstep[9];
    char dsname[45];
    uint32_t lines;
    uint32_t key;
} jes_dd;

typedef struct jes_dd_list {
    jes_dd dd[JES_MAX_DDS];
    int ndd;
    bool truncated;
    char err[96];
} jes_dd_list;

/** Fixed-size buffer holding lines read from one spool dataset. */
typedef struct jes_spool {
    char line[JES_SPOOL_LINES][JES_SPOOL_COLS];
    int nline;
    bool truncated;
    char err[96];
} jes_spool;

/* Pure parsers (compiled and unit-tested on Linux as well as z/OS). */
bool jes_parse_job_terse(const unsigned char *tr, size_t len, jes_job *out);
void jes_parse_job_j2(const unsigned char *j2, size_t len, jes_job *out);
bool jes_parse_dd_verbose(const unsigned char *sv, size_t len, jes_dd *out);

/* Live JES2 operations (z/OS; on other hosts set err and return false). */
bool jes_list_jobs(jes_work *w, jes_job_list *out);
bool jes_list_dds(jes_work *w, const char *jobid, jes_dd_list *out);
bool jes_read_spool(jes_work *w, const char *dsname, jes_spool *out);
bool jes_modify_job(jes_work *w, const char *jobid, int act, char *msg,
                    size_t mlen);

#endif /* ZTOP_JES_H */

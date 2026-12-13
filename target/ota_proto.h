/*
 * ota_proto.h - the wire protocol between the actuator (/dev/brake), the
 * ACC controllers (accd) and the update supervisor (swapd).
 *
 *   actuator  resource manager on /dev/brake (resmgr_attach + iofunc).
 *             Owns the 1 kHz clock (timer_create -> SIGEV_PULSE), simulates
 *             the vehicle, publishes one sensor frame per cycle and releases
 *             every registered controller with a MsgSendPulse(TICK, cycle).
 *             Accepts write()s of struct brake_cmd; only the command carrying
 *             the current owner token actuates.
 *   accd      controller. name_attach("accd_<pid>") gives it a channel that
 *             receives the tick pulses, swapd's control messages and the
 *             state-snapshot request from its successor.
 *   swapd     posix_spawn()s a new accd, watches its shadow run, hands the
 *             owner token over at a cycle boundary, keeps the old one warm
 *             and rolls back on any fault.
 *
 * Copyright (c) 2026 Carter Cole. MIT licensed.
 */
#ifndef OTA_PROTO_H
#define OTA_PROTO_H

#include <stdint.h>
#include <devctl.h>
#include <sys/neutrino.h>

#define BRAKE_PATH      "/dev/brake"
#define OTA_PERIOD_NS   1000000ull          /* 1 kHz */
#define OTA_BUDGET_NS    500000ull          /* soft per-cycle budget: command within 500 us */
#define OTA_FRAME_RING  4096                /* sensor frames kept for catch-up/replay */
#define OTA_MAX_CTL     4

/* Pulse codes (actuator -> controller, actuator -> swapd) */
#define PC_TICK_ACTIVE   (_PULSE_CODE_MINAVAIL + 1)   /* value = cycle; you own the actuator */
#define PC_TICK_FOLLOW   (_PULSE_CODE_MINAVAIL + 2)   /* value = cycle; shadow / hot standby */
#define PC_FAULT         (_PULSE_CODE_MINAVAIL + 3)   /* value = fault code (to swapd) */
#define PC_STOP          (_PULSE_CODE_MINAVAIL + 4)   /* actuator shutting down */

/* Controller roles as the actuator sees them */
enum ctl_role { ROLE_NONE = 0, ROLE_ACTIVE, ROLE_SHADOW, ROLE_STANDBY };

/* Fault codes for PC_FAULT and status */
enum ota_fault {
    FAULT_NONE = 0,
    FAULT_ACTIVE_MISSING,       /* owner sent no command for a cycle (heartbeat lost / overrun) */
    FAULT_ACTIVE_ENVELOPE,      /* owner sent NaN / inf / out-of-envelope command */
    FAULT_ACTIVE_GONE,          /* owner process died (io_close_ocb) */
    FAULT_DIVERGENCE,           /* active and standby disagree beyond tolerance */
};

/* One sensor frame. Published by the actuator at the release of each cycle. */
struct brake_frame {
    uint64_t cycle;
    uint64_t t_ns;              /* simulated time */
    double   gap_m;             /* radar gap to the lead car (noisy) */
    double   vrel_mps;          /* radar relative speed lead - ego (noisy) */
    double   v_mps;             /* ego speed (wheel speed) */
    double   a_mps2;            /* ego actual acceleration */
};

/* One command. Written with write(fd, &cmd, sizeof cmd) to /dev/brake. */
#define BRAKE_CMD_MAGIC 0x4f544131u   /* "OTA1" */
struct brake_cmd {
    uint32_t magic;
    uint32_t token;             /* generation token from DCMD_BRAKE_REGISTER */
    uint64_t cycle;             /* the cycle this command answers */
    double   a_cmd;             /* requested acceleration, m/s^2 (negative = brake) */
    uint32_t version;           /* controller version, for logs */
    uint32_t compute_ns;        /* controller-measured compute time */
};

/* Actuation envelope: anything else is rejected as an envelope violation. */
#define ENVELOPE_MIN  (-8.0)
#define ENVELOPE_MAX  ( 3.0)

/* ---- devctl()s on /dev/brake ---- */
struct brake_register {         /* in: chid, version, flags; out: token, cycle */
    int32_t  chid;
    uint32_t version;
    uint32_t flags;
#define REG_CLAIM_IF_FREE 1u    /* become owner at the next cycle if nobody owns the actuator */
    uint32_t token;
    uint64_t cycle;
};

struct brake_handoff {          /* in: token; out: the cycle the new owner starts at */
    uint32_t token;
    uint32_t pad;
    uint64_t at_cycle;
};

struct brake_ctl_status {
    uint32_t token;
    int32_t  pid;
    uint32_t version;
    uint32_t role;              /* enum ctl_role */
    uint64_t cmds;              /* commands accepted */
    uint64_t follow_cycles;     /* cycles compared while not active */
    double   max_div;           /* max |a_follow - a_active| while compared */
    uint64_t div_over;          /* cycles with divergence > tolerance */
    uint64_t follow_missing;    /* cycles this follower sent nothing */
};

struct brake_status {
    uint64_t cycle;             /* last released cycle */
    uint32_t owner_token;
    uint32_t pending_token;
    uint64_t missed;            /* cycles with no valid command at actuation */
    uint64_t fallback;          /* cycles actuated from the standby/shadow command */
    uint64_t late;              /* commands that arrived after their cycle closed */
    uint64_t dup;               /* duplicate commands for one cycle */
    uint64_t rejected;          /* commands with an unknown/stale token (EPERM) */
    uint64_t envelope;          /* envelope violations */
    uint64_t faults;            /* PC_FAULT pulses sent */
    uint32_t last_fault;        /* enum ota_fault */
    uint32_t last_fault_token;
    uint64_t last_fault_cycle;
    uint64_t handoffs;
    uint64_t skipped_periods;   /* releases the tick thread could not make (lost CPU time) */
    double   tol;               /* divergence tolerance m/s^2 */
    uint32_t nctl;
    uint32_t pad;
    struct brake_ctl_status ctl[OTA_MAX_CTL];
};

struct brake_mark {             /* free-form marker written into the CSV (swap phases) */
    char text[56];
};

#define DCMD_BRAKE_REGISTER  __DIOTF(_DCMD_MISC, 0x41, struct brake_register)
#define DCMD_BRAKE_GETFRAME  __DIOTF(_DCMD_MISC, 0x42, struct brake_frame)   /* in: .cycle */
#define DCMD_BRAKE_HANDOFF   __DIOTF(_DCMD_MISC, 0x43, struct brake_handoff)
#define DCMD_BRAKE_RETIRE    __DIOT (_DCMD_MISC, 0x44, uint32_t)            /* token */
#define DCMD_BRAKE_STATUS    __DIOF (_DCMD_MISC, 0x45, struct brake_status)
#define DCMD_BRAKE_SUBSCRIBE __DIOT (_DCMD_MISC, 0x46, int32_t)             /* chid for PC_FAULT */
#define DCMD_BRAKE_MARK      __DIOT (_DCMD_MISC, 0x47, struct brake_mark)

/* ---- messages on a controller's own channel (name_attach "accd_<pid>") ---- */
#define ACCD_MSG_BASE   (_IO_MAX + 0x100)
enum accd_msg_type {
    ACCD_SNAPSHOT = ACCD_MSG_BASE + 1,  /* successor asks for internal state, replied between cycles */
    ACCD_EXIT,                          /* swapd: leave now (after RETIRE) */
    ACCD_PING,                          /* swapd: status */
};

struct accd_msg {
    uint16_t type;
    uint16_t subtype;
    uint32_t pad;
};

/* Controller state, versioned so a newer controller can import an older one. */
#define ACCD_STATE_SCHEMA_V1 1u
#define ACCD_STATE_SCHEMA_V2 2u
struct accd_state {
    uint32_t schema;
    uint32_t version;
    uint64_t last_cycle;        /* state is "after computing last_cycle" */
    uint64_t seq;               /* commands sent */
    double   integ;             /* gap-error integrator */
    double   a_prev;            /* last command */
    uint32_t mode;              /* 0 = follow, 1 = cruise (no target) */
    uint32_t pad;
    /* schema 2 */
    double   vrel_filt;         /* filtered relative speed */
    double   gap_filt;          /* filtered gap */
};

struct accd_ping_reply {
    uint32_t version;
    uint32_t role;
    uint64_t last_cycle;
    uint64_t seq;
};

#endif

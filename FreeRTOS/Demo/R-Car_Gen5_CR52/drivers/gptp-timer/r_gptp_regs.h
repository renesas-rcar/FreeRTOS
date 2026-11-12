/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef R_GPTP_REGS_H
#define R_GPTP_REGS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* Base address (PTPRO) of each gPTP instance */
#define GPTP_NS_RSW3          (0xC9C89000u)
#define GPTP_NS_TSNES(n)      (0xC9CA8000u + 0x1000u * (n))   /* n = 0..7 */
#define GPTP_S_RSW3           (0xC9C88000u)
#define GPTP_S_TSNES(n)       (0xC9CA0000u + 0x1000u * (n))   /* n = 0..7 */

/* ---- Common ---- */
#define PTP_TN                (2u) /* Number of gPTP timers per instance */
#define PTPIPV                (0x000u)
#define PTPTMEC               (0x010u)
#define PTPTMDC               (0x014u)
#define PTPTIVC(t)            (0x020u + 0x40u * (uintptr_t)(t))
#define PTPTOVC0(t)           (0x030u + 0x40u * (uintptr_t)(t))
#define PTPTOVC1(t)           (0x034u + 0x40u * (uintptr_t)(t))
#define PTPTOVC2(t)           (0x038u + 0x40u * (uintptr_t)(t))
#define PTPAVTPTM0(t)         (0x040u + 0x40u * (uintptr_t)(t))
#define PTPAVTPTM1(t)         (0x044u + 0x40u * (uintptr_t)(t))
#define PTPGPTPTM0(t)         (0x050u + 0x40u * (uintptr_t)(t))
#define PTPGPTPTM1(t)         (0x054u + 0x40u * (uintptr_t)(t))
#define PTPGPTPTM2(t)         (0x058u + 0x40u * (uintptr_t)(t))
#define PTPMCCC(i)            (0x200u + 0x10u * (uintptr_t)(i))
#define PTPMCCM0(i)           (0x204u + 0x10u * (uintptr_t)(i))
#define PTPMCCM1(i)           (0x208u + 0x10u * (uintptr_t)(i))
#define PTPMCCM2(i)           (0x20Cu + 0x10u * (uintptr_t)(i))
#define PTPMCRC(m)            (0x300u + 0x10u * (uintptr_t)(m))
#define PTPMCRTC0(m)          (0x304u + 0x10u * (uintptr_t)(m))
#define PTPMCRTC1(m)          (0x308u + 0x10u * (uintptr_t)(m))
#define PTPMCRTC2(m)          (0x30Cu + 0x10u * (uintptr_t)(m))
#define PTPMCPC(p)            (0x400u + 0x04u * (uintptr_t)(p))
#define PTPIS0                (0x700u)
#define PTPIE0                (0x704u)
#define PTPID0                (0x708u)
#define PTPIS1                (0x710u)
#define PTPIE1                (0x714u)
#define PTPID1                (0x718u)
#define PTPSCR0               (0x780u)
#define PTPSCR1               (0x784u)
#define PTPSCR2               (0x788u)

/* ---- gPTPa only (RSW3, TSNES1..7) ---- */
#define PTPA_CCC0(c)          (0x500u + 0x08u * (uintptr_t)(c))
#define PTPA_CCC1(c)          (0x504u + 0x08u * (uintptr_t)(c))

/* ---- gPTPb only (TSNES0) ---- */
#define PTPB_CCC0(c)          (0x480u + 0x08u * (uintptr_t)(c))
#define PTPB_CCC1(c)          (0x484u + 0x08u * (uintptr_t)(c))
#define PTPB_MCCCA(j)         (0x500u + 0x10u * (uintptr_t)(j))   /* j = 0..MEDIA_CAPT_ADD_N-1 */
#define PTPB_MCCMA0(j)        (0x504u + 0x10u * (uintptr_t)(j))
#define PTPB_MCCMA1(j)        (0x508u + 0x10u * (uintptr_t)(j))
#define PTPB_MCCMA2(j)        (0x50Cu + 0x10u * (uintptr_t)(j))
#define PTPB_IS2              (0x720u)
#define PTPB_IE2              (0x724u)
#define PTPB_ID2              (0x728u)
#define PTPB_SCR3             (0x78Cu)

/* Register detailed explanation */
#define PTPIPV_IPV_RSW3_TSNES       (4u)                            /* R-Switch-3.0 and TSN-ES port 1-7 */
#define PTPIPV_IPV_TSNES0           (5u)                            /* TSN-ES port 0 */
#define PTPTMEC_TE(t)               (1u << (t))          /* Timer Enable, write 1 to set */
#define PTPTMDC_TD(t)               (1u << (t))          /* Timer Disable, write 1 to clear TE[t] */
#define PTPGPTPTM0_GPTPP0_MASK      (0x3FFFFFFFu)                   /* [29:0] nanosecond part */
#define PTPGPTPTM2_GPTPP2_MASK      (0x0000FFFFu)                   /* [15:0] second upper 16 bits */
#define PTPSCR0_TRSL(t)             (1u << (t))          /* Timer t registers accessible by both APBs */
#define PTPSCR2_VRSL                (1u << 16u)                      /* PTPIPV accessible by both APBs */

#ifdef __cplusplus
}
#endif

#endif /* R_GPTP_REGS_H */
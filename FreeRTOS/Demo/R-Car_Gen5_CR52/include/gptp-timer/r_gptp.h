/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#ifndef R_GPTP_H
#define R_GPTP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/**
 * @brief gPTP hardware instance
 *
 */
typedef enum
{
    GPTP_INST_RSW3 = 0,           /* R-Switch-3 main (gPTPa) */
    GPTP_INST_TSNES0,             /* TSN-ES0 (gPTPb)         */
    GPTP_INST_TSNES1,             /* TSN-ES1 (gPTPa) */
    GPTP_INST_TSNES2,             /* TSN-ES2 (gPTPa) */
    GPTP_INST_TSNES3,             /* TSN-ES3 (gPTPa) */
    GPTP_INST_TSNES4,             /* TSN-ES4 (gPTPa) */
    GPTP_INST_TSNES5,             /* TSN-ES5 (gPTPa) */
    GPTP_INST_TSNES6,             /* TSN-ES6 (gPTPa) */
    GPTP_INST_TSNES7,             /* TSN-ES7 (gPTPa) */
    GPTP_INST_NUM
} e_gptp_inst_t;

/**
 * @brief Operation mode
 *
 */
typedef enum
{
    GPTP_MODE_ATTACH = 0,         /* Read-only: timer must already be running (configured by another owner) */
    GPTP_MODE_OWNER               /* Configure increment value and start the timer (standalone use)       */
} e_gptp_mode_t;

/**
 * @brief gPTP register access path.
 *
 * The selected access path must match the system security configuration.
 * For NONSECURE access, the required gPTP security permissions must be
 * configured before R_GPTP_Init().
 */
typedef enum
{
    GPTP_ACCESS_SECURE = 0,
    GPTP_ACCESS_NONSECURE
} e_gptp_access_t;

/**
 * @brief Return code
 *
 */
typedef enum
{
    GPTP_OK = 0,
    GPTP_ERR_PARAM,               /* Invalid argument                                         */
    GPTP_ERR_STATE,               /* Not initialized / already initialized                    */
    GPTP_ERR_HW,                  /* Hardware access, configuration, or validation failed     */
    GPTP_ERR_NOT_RUNNING,         /* ATTACH: timer is disabled, increment is zero, or timer registers are inaccessible */
    GPTP_ERR_BUSY                 /* OWNER: timer is already running (owned by someone else)  */
} e_gptp_err_t;

/**
 * @brief Init configuration
 *
 */
typedef struct
{
    e_gptp_mode_t   mode;
    e_gptp_access_t access;
    uint32_t        clk_hz;       /* gPTP input clock [Hz]; used only in OWNER mode */
} st_gptp_cfg_t;

/**
 * @brief gPTP time
 *
 */
typedef struct
{
    uint64_t sec;                   /* Seconds, 48-bit valid       */
    uint32_t nsec;                  /* Nanoseconds, 0..999,999,999 */
} st_gptp_time_t;

/**
 * @brief Initialize a gPTP timer.
 *
 * ATTACH: no register write. 
 * OWNER: writes increment value then enables the timer.
 * 
 * Please note that gPTP module is located in the same power domain as Ethernet Switch(RSwitch3). 
 * gPTP cannot be used when the Ethernet Switch power domain is off.
 * Therefore, users need to call R_GPTP_PowerDomainOn() if use OWNER mode before init gPTP timer.
 *
 * @param[in] inst  - gPTP instance.
 * @param[in] timer - Timer index.
 * @param[in] p_cfg - Configuration.
 *
 * @retval GPTP_OK if successful.
 */
e_gptp_err_t R_GPTP_Init(e_gptp_inst_t inst, uint32_t timer, const st_gptp_cfg_t *p_cfg);

/**
 * @brief Deinitialize a gPTP timer.
 *
 * ATTACH: releases driver state only. The hardware timer is NOT stopped.
 * OWNER:  disables the hardware timer, then releases driver state.
 *
 * @param[in] inst  - gPTP instance.
 * @param[in] timer - Timer index.
 *
 * @retval GPTP_OK              Success.
 */
e_gptp_err_t R_GPTP_Deinit(e_gptp_inst_t inst, uint32_t timer);

/**
 * @brief Read current gPTP time.
 *
 * @param[in]  inst   - gPTP instance.
 * @param[in]  timer  - Timer index.
 * @param[out] p_time - Pointer to store the current gPTP time.
 *
 * @retval GPTP_OK if successful.
 */
e_gptp_err_t R_GPTP_GetTime(e_gptp_inst_t inst, uint32_t timer, st_gptp_time_t *p_time);

/**
 * @brief Power on the power domain that contains the gPTP module.
 *
 * gPTP shares its power domain with Ethernet Switch (RSwitch3), so this turns
 * on the whole domain. If it is already ON, nothing changes.
 * Call this before R_GPTP_Init() if users use OWNER mode.
 *
 * @retval GPTP_OK      Domain is ON.
 * @retval GPTP_ERR_HW  Power control request failed.
 */
e_gptp_err_t R_GPTP_PowerDomainOn(void);

/**
 * @brief Power off the power domain that contains the gPTP module.
 *
 * @warning When using time synchronization with the following modules,
 *          do not turn off the power to the Ethernet Switch module.
 *          (RS-CANFD, CAN-XL, PCIE4/6 or RSwitch3)
 *
 * @retval GPTP_OK        Domain is OFF.
 * @retval GPTP_ERR_HW    Power control request failed.
 */
e_gptp_err_t R_GPTP_PowerDomainOff(void);

#ifdef __cplusplus
}
#endif

#endif /* R_GPTP_H */
/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include "FreeRTOS.h"
#include "task.h"

#include <stdio.h>
#include <stdint.h>

#include "interrupts.h"
#include "pfc/r_pfc_api.h"
#include "device_tree.h"
#include "state-manager/r_state_manager.h"
#include "state-manager/r_power_domain_id.h"
#include "rcar_utils.h"
#include "board.h"
#include "gptp-timer/r_gptp.h"

#define main_GPTP_Timer_TASK_PRIORITY        ( tskIDLE_PRIORITY + 1 )
#define GPTP_TEST_INST                       (GPTP_INST_RSW3)
#define GPTP_TEST_TIMER                      (0u)
#define GPTP_TEST_CLK_HZ                     (687500000u)
#define GPTP_TEST_DELAY_MS                   (1000u)
#define GPTP_TEST_READ_COUNT                 (5u)

/*-----------------------------------------------------------*/

/*
 * Configure the hardware as necessary to run this demo.
 */
static void prvSetupHardware( void );

static void prvGPTPTimerTask( void *pvParameters );
extern char _RAM_START;

/*-----------------------------------------------------------*/

int main( void )
{
	/* Configure the hardware ready to run the demo. */
	prvSetupHardware();
    
    xTaskCreate( prvGPTPTimerTask, "GPTP_timer_task", configMINIMAL_STACK_SIZE * 10, NULL, main_GPTP_Timer_TASK_PRIORITY, NULL );
    /* Start the tasks and timer running. */
    vTaskStartScheduler();
    for( ;; )
    {
    }
	/* Don't expect to reach here. */
	return 0;
}
/*-----------------------------------------------------------*/

static void prvSetupHardware( void )
{
	/* Ensure no interrupts execute while the scheduler is in an inconsistent
	state.  Interrupts are automatically enabled when the scheduler is
	started. */
	portDISABLE_INTERRUPTS();

	Irq_Setup();

    (void)pfcInitModules(getModuleConfigs());
}

static void prvGPTPTimerTask(void *pvParameters)
{
    st_gptp_cfg_t  cfg;
    st_gptp_time_t time;
    e_gptp_err_t   ret;
    uint32_t         i;
    uint64_t previous_ns = 0u;
    uint64_t current_ns;
    e_power_state_t power_state;
    /* Remove compiler warning about unused parameter. */
    (void)pvParameters;

#if (BOARD == MDP_X5H_HIL || BOARD == MDP_AIACC_HIL)
    vTaskDelay(3000);
#endif

    /*
    * OWNER mode : boot with dummy U-Boot to avoid conflicting gPTP configuration.
    * ATTACH mode: boot with another OS that configures and owns the gPTP timer, e.g. QNX.
    */
    cfg.mode   = GPTP_MODE_OWNER;
    cfg.access = GPTP_ACCESS_SECURE;
    cfg.clk_hz = GPTP_TEST_CLK_HZ;

    if (cfg.mode == GPTP_MODE_ATTACH)
    {
        vTaskDelay(20000); /* Delay waiting another OS (e.g. QNX) boot and setting gPTP first */
    }

    /*
     * gPTP is located in the RSW power domain.
     * The power domain must be enabled before accessing gPTP registers.
     */
    R_StateManager_Power_Get(X5H_POWER_DOMAIN_ID_RSW, &power_state);
    if (power_state == POWER_OFF)
    {
        R_StateManager_PowerOn(X5H_POWER_DOMAIN_ID_RSW);
    }

    /************************************************************************
     * TC1: R_GPTP_Init
     **************************************************************************/
    printf("\n[TC1] R_GPTP_Init\n");

    ret = R_GPTP_Init(GPTP_TEST_INST, GPTP_TEST_TIMER, &cfg);

    if (ret == GPTP_OK)
    {
        printf("[TC1] PASS: Init success\n");
    }
    else
    {
        printf("[TC1] FAIL: ret = %d\n", (int)ret);
        vTaskDelete(NULL);
        return;
    }

    /**************************************************************************
     * TC2: R_GPTP_GetTime
     **************************************************************************/
    printf("\n[TC2] R_GPTP_GetTime\n");
    printf("Read gPTP time every %lu ms, %lu times.\n",
           (unsigned long)GPTP_TEST_DELAY_MS,
           (unsigned long)GPTP_TEST_READ_COUNT);

    for (i = 0u; i < GPTP_TEST_READ_COUNT; i++)
    {
        taskENTER_CRITICAL();

        ret = R_GPTP_GetTime(GPTP_TEST_INST, GPTP_TEST_TIMER, &time);

        taskEXIT_CRITICAL();

        if (ret != GPTP_OK)
        {
            printf("[TC2] FAIL: GetTime ret = %d\n", (int)ret);
            break;
        }

        current_ns = (uint64_t)time.sec * 1000000000ULL + time.nsec;

        printf("[TC2] %lu: %llu.%09lu s",
            (unsigned long)(i + 1u),
            (unsigned long long)time.sec,
            (unsigned long)time.nsec);

        if (i > 0u)
        {
            printf(" | delta = %llu.%09llu s",
                (unsigned long long)((current_ns - previous_ns) / 1000000000ULL),
                (unsigned long long)((current_ns - previous_ns) % 1000000000ULL));
        }

        printf("\n");

        previous_ns = current_ns;

        vTaskDelay(GPTP_TEST_DELAY_MS);
    }

    if (ret == GPTP_OK)
    {
        printf("[TC2] Pass if each timestamp increases by approximately %lu ms.\n",
               (unsigned long)GPTP_TEST_DELAY_MS);
    }

    /**************************************************************************
     * TC3: R_GPTP_Deinit
     **************************************************************************/
    printf("\n[TC3] R_GPTP_Deinit\n");

    ret = R_GPTP_Deinit(GPTP_TEST_INST, GPTP_TEST_TIMER);

    if (ret == GPTP_OK)
    {
        printf("[TC3] PASS: Deinit success\n");
    }
    else
    {
        printf("[TC3] FAIL: ret = %d\n", (int)ret);
    }

    /**************************************************************************
     * End
     **************************************************************************/
    printf("\ngPTP timer test completed.\n");

    vTaskDelete(NULL);
}

/*-----------------------------------------------------------*/

int printf_raw(const char *format, ...);

void vMainAssertCalled( const char *pcFileName, uint32_t ulLineNumber )
{
    /* Don't use printf as it uses FreeRTOS resources */
    printf_raw("ASSERT!  Line %d of file %s\n", ulLineNumber, pcFileName);
    taskENTER_CRITICAL();
    for( ;; );
}

void vDeleteCallingTask( void )
{
     vTaskDelete( NULL );
}

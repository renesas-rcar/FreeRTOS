/*
 * FreeRTOS Kernel V11.3.0
 * Copyright (C) 2021 Amazon.com, Inc. or its affiliates.  All Rights Reserved.
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * http://www.FreeRTOS.org
 * http://github.com/FreeRTOS
 *
 */

/* Scheduler include files. */
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "interrupts.h"
#include "stdio.h"
#include "i2c/r_i2c.h"
#define main_I2C_TASK_PRIORITY        ( tskIDLE_PRIORITY + 1 )
#include "pfc/r_pfc_api.h"

#include "device_tree.h"

#include "dmac/dmac_common.h"
#include "rcar_utils.h"

#define TCAL9539	0x77
#define PTN3222 	0x43
#define MAX96726A_1	0x31
#define MAX96726A_2	0x33
#define RC21214		0x09
#define RC21214_REG_ADDR 0xFC
#define TCAL9539_REG_ADDR   0x03
#define PTN3222_REG_ADDR 	0x02

#define I2C_APP_SIZE (configMINIMAL_STACK_SIZE * 2)
#define I2C_TEST_CHANNEL_COUNT 				(2)
#define TIMEOUT								(8000)
/*-----------------------------------------------------------*/

/*
 * Configure the hardware as necessary to run this demo.
 */
static void prvSetupHardware( void );

static void prvI2CTask( void *pvParameters );
static void i2cUserCallback(void *data);

static bool transfer_success = false;
static SemaphoreHandle_t xI2C_Semaphore;
static bool g_tc1_pio_init_ok = false;
static bool g_tc1_dma_init_ok = false;
static bool g_tc2_pio_rw_ok   = false;  /* Write-then-readback matched */
static bool g_tc3_dma_rw_ok   = false;  /* Write-then-readback matched */
static bool g_tc4_dma_intr_read_ok  = false; /* DMA read completed via interrupt */
static bool g_tc5_dma_intr_write_ok = false; /* DMA write completed via interrupt */
static bool g_tc7_dma_cont_ok = false; /* DMA continuous write/read, readback matched */
static bool g_channel_failed[I2C_TEST_CHANNEL_COUNT + 1];
static void vPrintTestSummary( void );
/*-----------------------------------------------------------*/

int main( void )
{
	/* Configure the hardware ready to run the demo. */
	prvSetupHardware();


	xTaskCreate( prvI2CTask, "prvI2CTask", I2C_APP_SIZE, NULL, main_I2C_TASK_PRIORITY, NULL);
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

static void prvI2CTask( void *pvParameters )
{
	/* Remove compiler warning about unused parameter. */
	( void ) pvParameters;

	vTaskDelay(3000); 

	/* For PIO mode */
	uint8_t send_data[] = { 0x03, 0x02};
	uint8_t result[1] = {0};
	uint8_t default_value[1] = {0}, restore_data[2];

	/* For DMA mode */
	uint8_t send_data_dma[] = { TCAL9539_REG_ADDR, 0x00, 0x01, 0x00 }; /* Register address - Data1 - Data2 - Data3 */
	uint8_t result_dma[4] = {0};
	uint8_t default_value_dma[4] = {0}, restore_data_dma[5];

	 /* For DMA continuous mode */
	uint8_t cont_tx[4]; /* 2 units, 1 unit = register address + 1 data byte */
	uint8_t cont_rx[1];
	uint8_t default_cont[1];
	uint8_t reg_out1 = TCAL9539_REG_ADDR;

	xI2C_Semaphore = xSemaphoreCreateBinary();
    if (xI2C_Semaphore == NULL) 
	{
        printf("ERROR: Cannot create semaphore for I2C\n");
        for( ;; )
		{
			vTaskDelay(1000);
		};
    }

	/* Device driver part for ch1 */
	i2c_instance_ctrl_t g_i2c_device_ctrl_1;
	i2c_master_cfg_t        g_i2c_device_cfg_1 =
	{
	    .channel       = 1,
	    .rate          = I2C_MASTER_RATE_FAST,
	    .slave         = TCAL9539,
	    .addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
	    .p_callback    = NULL,     // Callback
	    .p_context     = &g_i2c_device_ctrl_1,
	};
	printf("------------- Start I2C Test -------------\r\n");
	
	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_1.channel);
	if (R_I2C_Open(&g_i2c_device_ctrl_1, &g_i2c_device_cfg_1) == 0)
	{
		g_tc1_pio_init_ok = true;
	}
	else
	{
		printf("Error: Cannot open I2C%d\n", g_i2c_device_cfg_1.channel);
		for (;;) {};
	}

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_1, 0x03, default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	printf("WRITE DATA \r\n");
	R_I2C_Write(&g_i2c_device_ctrl_1, send_data, sizeof(send_data), 0);
	printf("WRITE DONE\r\n");

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_1, 0x03, (uint8_t *)&result, sizeof(result));
	printf("READ DATA: ");
	for(uint8_t i = 0;i < sizeof(result); i++)
		printf("0x%x\t", result[i]);
	printf("\r\n");

	if (result[0] == send_data[1]) {
	    printf(">>> TEST OK <<<\r\n");
		g_tc2_pio_rw_ok = true;
	} else {
	    printf(">>> TEST FAILED <<<\r\n");
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	/* Restore original value */
	restore_data[0] = 0x03;
	restore_data[1] = default_value[0];

	R_I2C_Write(&g_i2c_device_ctrl_1, restore_data, sizeof(restore_data), 0);
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_1, 0x03, default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");
	R_I2C_Close(&g_i2c_device_ctrl_1);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_1.channel);



	/* Coding for channel 0*/
	i2c_instance_ctrl_t g_i2c_device_ctrl_0;
	i2c_master_cfg_t        g_i2c_device_cfg_0 =
	{
	    .channel       = 0,
	    .rate          = I2C_MASTER_RATE_FAST,
	    .slave         = MAX96726A_2,
	    .addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
	    .p_callback    = NULL,     // Callback
	    .p_context     = &g_i2c_device_ctrl_0,
	};

	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_0.channel);
	R_I2C_Open(&g_i2c_device_ctrl_0, &g_i2c_device_cfg_0);

	uint16_t Addr = 0x73;
	int8_t   no_bytes = 2;	// number of bytes to send for the register address (16-bit → 2 bytes)
	uint8_t  send_byte[no_bytes];
	uint8_t write_data[3];

	Addr = 0x31;
	no_bytes = 2;	// number of bytes to send for the register address (16-bit → 2 bytes)
	send_byte[no_bytes];
	write_data[3];
	//uint8_t result[1];

	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;
	R_I2C_Write(&g_i2c_device_ctrl_0, &send_byte[0], no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_0, default_value, sizeof(default_value), false);
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	printf("WRITE DATA \r\n");
	write_data[0] = send_byte[0];   // MSB of address
	write_data[1] = send_byte[1];   // LSB of address
	write_data[2] = 0xa2;            // Data to write
	R_I2C_Write(&g_i2c_device_ctrl_0, write_data, sizeof(write_data), 0);
	printf("WRITE DONE\r\n");

	/* Read back to verify */
	R_I2C_Write(&g_i2c_device_ctrl_0, &send_byte[0], no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_0, result, sizeof(result), false);
	printf("READ DATA AFTER WRITE: 0x%x\t", result[0]);
	printf("\r\n");

	if (result[0] == write_data[2]) {
		printf(">>> TEST OK <<<\r\n");
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_channel_failed[g_i2c_device_cfg_0.channel] = true;
	}


	write_data[2] = default_value[0];
	R_I2C_Write(&g_i2c_device_ctrl_0, write_data, sizeof(write_data), 0);

	/* Read again to confirm restore */
	R_I2C_Write(&g_i2c_device_ctrl_0, send_byte, no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_0, default_value, sizeof(default_value), false);
	printf("DEFAULT VALUE: 0x%x\t", default_value[0]);
	printf("\r\n");

	R_I2C_Close(&g_i2c_device_ctrl_0);
	printf("------------- PIO Test: END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_0.channel);

	////////////////////////////////////////////////////////////////////////////////////////////////////////
	/* Device driver part for channel 1*/
	g_i2c_device_cfg_1 = (i2c_master_cfg_t)
	{
		.channel        = 1,
		.rate           = I2C_MASTER_RATE_FAST,
		.slave          = TCAL9539,
		.addr_mode      = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_single     = true,
		.p_context      = &g_i2c_device_ctrl_1,
		.dmac_unit      = RT_DMAC0,
		.dmac_channel   = DMAC_CH3,
		.dmac_irq_id    = INTID_RTDMA0_CH3
	};

     send_data_dma[0] = TCAL9539_REG_ADDR;
     send_data_dma[1] = 0x03;
     send_data_dma[2] = 0x02;
     send_data_dma[3] = 0x03;

    printf("------------- DMA Test: START TEST I2C CHANNEL %d DMA MODE -------------\r\n", g_i2c_device_cfg_1.channel);
	
	/* Open I2C */
	if (R_I2C_Open(&g_i2c_device_ctrl_1, &g_i2c_device_cfg_1) == 0)
	{
		g_tc1_dma_init_ok = true;
	}
	else
	{
		printf("Error: Cannot open I2C%d\n", g_i2c_device_cfg_1.channel);
		for (;;) {};
	}

	/* Set interrupt I2C */
	if (R_I2C_CallbackSet(&g_i2c_device_ctrl_1, (void *)i2cUserCallback, &g_i2c_device_ctrl_1, NULL) != 0)
	{
		printf("Error: Interrupt callback set failed for I2C%d\n", g_i2c_device_cfg_1.channel);
		for (;;) {};
	}
	/* Read default value */
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_1, send_data_dma[0], default_value_dma, sizeof(default_value_dma));
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		if (transfer_success == true)
		{
			R_UTILS_ReadMemForDMA(default_value_dma, sizeof(default_value_dma));
			printf("DEFAULT VALUE: ");
			for (uint8_t i = 0; i < sizeof(default_value_dma); i++)
				printf("0x%02x\t", default_value_dma[i]);
			printf("\r\n");
			transfer_success = false;
			g_tc4_dma_intr_read_ok = true;
		}
		else 
		{
			printf("ERROR: I2C transfer failed\n");
			for (;;) {};
		}
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_1.channel);
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	/* Write data */
	printf("WRITE DATA\r\n");
	R_I2C_Write(&g_i2c_device_ctrl_1, send_data_dma, sizeof(send_data_dma), 0);
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		g_tc5_dma_intr_write_ok = transfer_success;
    	printf("WRITE %s\r\n", transfer_success ? "DONE" : "FAILED");
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_1.channel);
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	/* Read again to check write OK or not */
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_1, send_data_dma[0], (uint8_t *)&result_dma, sizeof(result_dma));
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		if (transfer_success == true)
		{
			R_UTILS_ReadMemForDMA(result_dma, sizeof(result_dma));
			printf("READ DATA: ");
			for (uint8_t i = 0; i < sizeof(result_dma); i++)
				printf("0x%02x\t", result_dma[i]);
			printf("\r\n");
			transfer_success = false;
		}
		else 
		{
			printf("ERROR: I2C transfer failed\n");
			for (;;) {};
		}
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_1.channel);
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	bool test_passed = true;
	for (uint8_t i = 0; i < 3; i++) { 
		if (result_dma[i] != send_data_dma[i+1]) { // result_dma[0,1,2] compare send_data_dma[1,2,3]
			test_passed = false;
			break;
		}
	}
	if (test_passed) {
		printf(">>> TEST OK <<<\r\n");
		g_tc3_dma_rw_ok = true;
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	/* Restore default value */
	restore_data_dma[0] = TCAL9539_REG_ADDR; // Register address
	restore_data_dma[1] = default_value_dma[0];
	restore_data_dma[2] = default_value_dma[1];
	restore_data_dma[3] = default_value_dma[2];
	restore_data_dma[4] = default_value_dma[3];
	printf("RESTORING ORIGINAL VALUES...\r\n");
	R_I2C_Write(&g_i2c_device_ctrl_1, restore_data_dma, sizeof(restore_data_dma), 0);
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		printf("WRITE RESTORE VALUE DONE\n");
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_1.channel);
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	/* Print restore value */
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_1, send_data_dma[0], default_value_dma, sizeof(default_value_dma));
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		if (transfer_success == true)
		{
			R_UTILS_ReadMemForDMA(default_value_dma, sizeof(default_value_dma));
			printf("RESTORED VALUE: ");
			for (uint8_t i = 0; i < sizeof(default_value_dma); i++)
				printf("0x%02x\t", default_value_dma[i]);
			printf("\r\n");
			transfer_success = false;
		}
		else 
		{
			printf("ERROR: I2C transfer failed\n");
			for (;;) {};
		}
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_1.channel);
		g_channel_failed[g_i2c_device_cfg_1.channel] = true;
	}

	/* Close instance */
	R_I2C_Close(&g_i2c_device_ctrl_1);
    printf("------------- DMA Test: END TEST I2C CHANNEL %d DMA MODE -------------\r\n", g_i2c_device_cfg_1.channel);
	
	 /* ---- Channel 1: DMA continuous ---- */
	printf("------------- DMA CONT Test: START TEST I2C CHANNEL 1 -------------\r\n");
	i2c_instance_ctrl_t g_i2c_device_ctrl_1c;
	i2c_master_cfg_t g_i2c_device_cfg_1c =
	{
		.channel = 1,
		.rate = I2C_MASTER_RATE_FAST,
		.slave = TCAL9539,
		.addr_mode = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_cont = true,
		.p_context = &g_i2c_device_ctrl_1c,
		.dmac_unit = RT_DMAC0,
		.dmac_channel = DMAC_CH3,
		.dmac_irq_id = INTID_RTDMA0_CH3
	};

	if ((R_I2C_Open(&g_i2c_device_ctrl_1c, &g_i2c_device_cfg_1c) != 0) ||
	(R_I2C_CallbackSet(&g_i2c_device_ctrl_1c, (void *)i2cUserCallback, &g_i2c_device_ctrl_1c, NULL) != 0))
	{
		printf("Error: Cannot open I2C%d (DMA cont)\n", g_i2c_device_cfg_1c.channel);
		g_channel_failed[g_i2c_device_cfg_1c.channel] = true;
	}
	else
	{
		/* [TEST] Save the original value, restored at the end. */
		R_I2C_ReadRegMap(&g_i2c_device_ctrl_1c, TCAL9539_REG_ADDR, default_cont, sizeof(default_cont));
		printf("DEFAULT VALUE: 0x%x\r\n", default_cont[0]);

		/* Write 2 units, 1 unit = register address (1 byte) + data (1 byte).
		* Both units write register 0x03, so the last value (0x02) wins */
		cont_tx[0] = TCAL9539_REG_ADDR; cont_tx[1] = 0x03; /* unit 0 */
		cont_tx[2] = TCAL9539_REG_ADDR; cont_tx[3] = 0x02; /* unit 1 */
		printf("WRITE DATA (DMA CONT)\r\n");
		if (R_I2C_WriteContinuous(&g_i2c_device_ctrl_1c, cont_tx, 2, 2) != 0)
		{
			printf("Error: Cannot start the transfer\n");
		}
		else if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
		}

		/* Read back 1 byte. Set the register pointer first: write the register address (PIO) */
		cont_rx[0] = 0xEE;
		R_I2C_Write(&g_i2c_device_ctrl_1c, &reg_out1, 1, 0);
		if (R_I2C_ReadContinuous(&g_i2c_device_ctrl_1c, cont_rx, 1, 1) != 0)
		{
			printf("Error: Cannot start the transfer\n");
		}
		else if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
		}
		else
		{
			R_UTILS_ReadMemForDMA(cont_rx, sizeof(cont_rx));
		}
		printf("READ DATA AFTER WRITE (DMA CONT): 0x%x\r\n", cont_rx[0]);

		if (cont_rx[0] == 0x02) 
		{
			printf(">>> TEST OK <<<\r\n");
			g_tc7_dma_cont_ok = true;
		} 
		else 
		{
			printf(">>> TEST FAILED <<<\r\n");
			g_channel_failed[g_i2c_device_cfg_1c.channel] = true;
		}

		/* [TEST] Restore the original value (PIO) */
		restore_data[0] = TCAL9539_REG_ADDR;
		restore_data[1] = default_cont[0];
		R_I2C_Write(&g_i2c_device_ctrl_1c, restore_data, sizeof(restore_data), 0);

		R_I2C_Close(&g_i2c_device_ctrl_1c);
	}
	printf("------------- END DMA CONT Test I2C CHANNEL 1 -------------\r\n");

	/* Delete semaphore */
	vSemaphoreDelete(xI2C_Semaphore);
	vPrintTestSummary();
    printf("<APP_END>\n");
	for( ;; )
	{
	};
}

/*-----------------------------------------------------------*/

static void vPrintTestSummary( void )
{
    printf("\r\n===================== TEST SUMMARY =====================\r\n");
    printf("TC1: Init i2c channel\r\n"
           "TC1 Result: %s\r\n",
           (g_tc1_pio_init_ok && g_tc1_dma_init_ok) ? "Passed" : "Failed");
    printf("TC2: Read/write PIO\r\n"
           "TC2 Result: %s\r\n",
           g_tc2_pio_rw_ok ? "Passed" : "Failed");
    printf("TC3: Read/write DMA\r\n"
           "TC3 Result: %s\r\n",
           g_tc3_dma_rw_ok ? "Passed" : "Failed");
    printf("TC4: Interrupt read (DMA)\r\n"
           "TC4 Result: %s\r\n",
           g_tc4_dma_intr_read_ok ? "Passed" : "Failed");
    printf("TC5: Interrupt write (DMA)\r\n"
           "TC5 Result: %s\r\n",
           g_tc5_dma_intr_write_ok ? "Passed" : "Failed");
 
	bool any_failed = false;
	for (uint8_t ch = 0; ch <= I2C_TEST_CHANNEL_COUNT; ch++)
	{
		if (g_channel_failed[ch])
		{
			any_failed = true;
			break;
		}
	}
 
    printf("TC6: Multi channel\r\n"
           "TC6 Result: %s\r\n",
           any_failed ? "Failed" : "Passed");

	if (any_failed)
	{
		for (uint8_t ch = 0; ch <= I2C_TEST_CHANNEL_COUNT; ch++)
		{
			if (g_channel_failed[ch])
			{
				printf("      -> Channel %d FAILED\r\n", ch);
			}
		}
	}
	printf("==========================================================\r\n\r\n");
}

void i2cUserCallback(void *data) 
{
	i2c_master_callback_args_t *p_args = (i2c_master_callback_args_t *) data; 
	i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_args->p_context; /* Saved for later use by users */

	if (p_args->event == I2C_MASTER_EVENT_RX_COMPLETE || p_args->event == I2C_MASTER_EVENT_TX_COMPLETE)
	{
		transfer_success = true;
	}
	else 
	{
		transfer_success = false;
	}

	/* Give semaphore to unblock waiting task */
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xSemaphoreGiveFromISR(xI2C_Semaphore, &xHigherPriorityTaskWoken);
    portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
}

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

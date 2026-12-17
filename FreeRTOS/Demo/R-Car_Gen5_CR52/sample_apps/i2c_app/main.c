/*
 * FreeRTOS Kernel V11.1.0
 * Copyright (C) 2021 Amazon.com, Inc. or its affiliates.  All Rights Reserved.
 * Copyright (c) 2025 Renesas Electronics Corporation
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
#include <string.h>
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

#define I2C_APP_SIZE (configMINIMAL_STACK_SIZE * 10)
#define TIMEOUT								(5000)

 /* Test values for DMA Continuous */
 #define TEST_INTR8     0x0F    /* 0x002F register */
 #define TEST_INTR10    0xa2   /* 0x0031 register */
/*-----------------------------------------------------------*/

/*
 * Configure the hardware as necessary to run this demo.
 */
static void prvSetupHardware( void );

static void prvI2CTask( void *pvParameters );
static void i2cUserCallback(void *data);

static bool transfer_success = false;
static SemaphoreHandle_t xI2C_Semaphore;

/* Each TC passes unless one of its checks fails */
static bool g_tc1_init_ok    = true; /* Open PIO / DMA */
static bool g_tc2_pio_8bit   = true; /* PIO, 8-bit register address  (ch1) */
static bool g_tc3_pio_16bit  = true; /* PIO, 16-bit register address (ch3, 4) */
static bool g_tc4_dma_8bit   = true; /* DMA, 8-bit register address  (ch6) */
static bool g_tc5_dma_16bit  = true; /* DMA, 16-bit register address (ch3, ch4) */
static bool g_tc6_multi_ok   = true;
static bool g_tc7_dma_cont   = true; /* DMA continuous write/read (ch3, ch4, ch6) */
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

	#if (BOARD == MDP_X5H_HIL)
	{
		vTaskDelay(3000);
	}
	#endif

	/* For PIO mode */
	uint8_t send_data[] = { 0x03, 0x02};
	uint8_t result[1] = {0};
	uint8_t default_value[1] = {0}, restore_data[2];

	/* For DMA normal mode */
	uint8_t send_data_dma[] = { RC21214_REG_ADDR, 0x00, 0x01, 0x00 }; /* Register address - Data1 - Data2 - Data3 */
	uint8_t result_dma[4] = {0};
	uint8_t default_value_dma[4] = {0}, restore_data_dma[5];

	 /* For DMA continuous mode */
	uint8_t cont_tx[8];
	uint8_t cont_rx[4];
	uint8_t default_cont[4];
	
	/* For 16bit address testing (ch3, ch4) */
	uint16_t Addr;
	uint8_t  no_bytes = 2;	// number of bytes to send for the register address (16-bit → 2 bytes)
	uint8_t  send_byte[2];  /* 16-bit register address: MSB, LSB */
	uint8_t  write_data[3];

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
	if (R_I2C_Open(&g_i2c_device_ctrl_1, &g_i2c_device_cfg_1) != 0)
	{
		printf("Error: Cannot open I2C%d\n", g_i2c_device_cfg_1.channel);
		g_tc1_init_ok = false;
	}
	R_I2C_TimeoutEventSet(&g_i2c_device_ctrl_1, 40);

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
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc2_pio_8bit = false;
		g_tc6_multi_ok = false;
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


	/* Device driver part for channel 2*/
	i2c_instance_ctrl_t g_i2c_device_ctrl_2;
	i2c_master_cfg_t        g_i2c_device_cfg_2 =
	{
		.channel       = 2,
		.rate          = I2C_MASTER_RATE_FAST,
		.slave         = TCAL9539,
		.addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
		.p_callback    = NULL,     // Callback
		.p_context     = &g_i2c_device_ctrl_2,
	};

	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_2.channel);
	R_I2C_Open(&g_i2c_device_ctrl_2, &g_i2c_device_cfg_2);

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_2, 0x03, default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	send_data[0] = 0x03;
	send_data[1] = 0x02;

	printf("WRITE DATA \r\n");
	R_I2C_Write(&g_i2c_device_ctrl_2, send_data, sizeof(send_data), 0);
	printf("WRITE DONE\r\n");

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_2, 0x03, (uint8_t *)&result, sizeof(result));
	printf("READ DATA: ");
	for(uint8_t i = 0;i < sizeof(result); i++)
		printf("0x%x\t", result[i]);
	printf("\r\n");

	if (result[0] == send_data[1]) {
		printf(">>> TEST OK <<<\r\n");
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc6_multi_ok = false;
	}

	/* Restore original value */
	restore_data[0] = 0x03;
	restore_data[1] = default_value[0];

	R_I2C_Write(&g_i2c_device_ctrl_2, restore_data, sizeof(restore_data), 0);
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_2, 0x03, default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");
	R_I2C_Close(&g_i2c_device_ctrl_2);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_2.channel);

	/* Device driver part for channel 3*/
	i2c_instance_ctrl_t g_i2c_device_ctrl_3;
	i2c_master_cfg_t        g_i2c_device_cfg_3 =
	{
		.channel       = 3,
		.rate          = I2C_MASTER_RATE_FAST,
		.slave         = MAX96726A_1,
		.addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
		.p_callback    = NULL,     // Callback
		.p_context     = &g_i2c_device_ctrl_3,
	};

	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_3.channel);
	R_I2C_Open(&g_i2c_device_ctrl_3, &g_i2c_device_cfg_3);

	Addr = 0x73;

	#if (BOARD == MDP_X5H_HIL)
	printf("Channel3 test result: NA. Cannot test channel3 on MDP X5H board currently\n");
	R_I2C_Close(&g_i2c_device_ctrl_3);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_3.channel);
	#else
	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;
	R_I2C_Write(&g_i2c_device_ctrl_3, &send_byte[0], no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_3, default_value, sizeof(default_value), false);
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	printf("WRITE DATA \r\n");
	write_data[0] = send_byte[0];   // MSB of address
	write_data[1] = send_byte[1];   // LSB of address
	write_data[2] = 0x2;            // Data to write
	R_I2C_Write(&g_i2c_device_ctrl_3, write_data, sizeof(write_data), 0);
	printf("WRITE DONE\r\n");

	R_I2C_Write(&g_i2c_device_ctrl_3, &send_byte[0], no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_3, result, sizeof(result), false);
	printf("READ DATA AFTER WRITE: 0x%x\t", result[0]);
	printf("\r\n");

	if (result[0] == write_data[2]) {
		printf(">>> TEST OK <<<\r\n");
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc3_pio_16bit = false;
		g_tc6_multi_ok = false;
	}

	/* Restore */
	write_data[2] = default_value[0];
	R_I2C_Write(&g_i2c_device_ctrl_3, write_data, sizeof(write_data), 0);


	R_I2C_Write(&g_i2c_device_ctrl_3, send_byte, no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_3, default_value, sizeof(default_value), false);
	printf("DEFAULT VALUE: 0x%x\t", default_value[0]);
	printf("\r\n");

	R_I2C_Close(&g_i2c_device_ctrl_3);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_3.channel);

	/* ---- Channel 3: DMA ---- */
	printf("------------- DMA Test: START TEST I2C CHANNEL 3 DMA MODE -------------\r\n");
	i2c_instance_ctrl_t g_i2c_device_ctrl_3d;
	i2c_master_cfg_t g_i2c_device_cfg_3d =
	{
		.channel      = 3,
		.rate         = I2C_MASTER_RATE_FAST,
		.slave        = MAX96726A_1,
		.addr_mode    = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_single   = true,
		.p_context    = &g_i2c_device_ctrl_3d,
		.dmac_unit    = SYS_DMAC2,
		.dmac_channel = DMAC_CH4,
		.dmac_irq_id  = INTID_SYSDMA2_CH4
	};
	uint8_t rx3[3] = {0};       /* DMA read needs at least 3 bytes */
	uint8_t default_dma3 = 0;

	/* Register address 0x0073 */
	Addr = 0x73;
	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;
	write_data[0] = send_byte[0];
	write_data[1] = send_byte[1];
	
	if ((R_I2C_Open(&g_i2c_device_ctrl_3d, &g_i2c_device_cfg_3d) != 0) ||
		(R_I2C_CallbackSet(&g_i2c_device_ctrl_3d, (void *)i2cUserCallback, &g_i2c_device_ctrl_3d, NULL) != 0))
	{
		printf("Error: Cannot open I2C3 (DMA)\n");
		g_tc5_dma_16bit = false;
		g_tc6_multi_ok = false;
	}
	else
	{
		/* Read the original value by DMA */
		R_I2C_Write(&g_i2c_device_ctrl_3d, send_byte, no_bytes, false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			g_tc5_dma_16bit = false;
		}

		R_I2C_Read(&g_i2c_device_ctrl_3d, rx3, sizeof(rx3), false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE) && (transfer_success == true))
		{
			R_UTILS_ReadMemForDMA(rx3, sizeof(rx3));
		}
		else
		{
			g_tc5_dma_16bit = false;
		}

		default_dma3 = rx3[0];
		printf("DEFAULT VALUE (DMA): 0x%x\r\n", default_dma3);

		/* Write 0x02 by DMA */
		printf("WRITE DATA (DMA)\r\n");
		write_data[2] = 0x2;
		R_I2C_Write(&g_i2c_device_ctrl_3d, write_data, sizeof(write_data), 0);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
			/* Only needed when the transfer fails (timeout, error, ...): stop the running transfer, then a new transfer can be started. */
			R_I2C_Abort(&g_i2c_device_ctrl_3d);
		}

		/* Read back by DMA */
		R_I2C_Write(&g_i2c_device_ctrl_3d, send_byte, no_bytes, false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
		}

		rx3[0] = 0;
		R_I2C_Read(&g_i2c_device_ctrl_3d, rx3, sizeof(rx3), false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE) && (transfer_success == true))
		{
			R_UTILS_ReadMemForDMA(rx3, sizeof(rx3));
		}
		printf("READ DATA AFTER WRITE (DMA): 0x%x\r\n", rx3[0]);

		if (rx3[0] == 0x2) {
			printf(">>> TEST OK <<<\r\n");
		} else {
			printf(">>> TEST FAILED <<<\r\n");
			g_tc5_dma_16bit = false;
			g_tc6_multi_ok = false;
		}

		/* Restore the original value by DMA */
		write_data[2] = default_dma3;
		R_I2C_Write(&g_i2c_device_ctrl_3d, write_data, sizeof(write_data), 0);
		xSemaphoreTake(xI2C_Semaphore, TIMEOUT);

		R_I2C_Close(&g_i2c_device_ctrl_3d);
	}
	printf("------------- END TEST I2C CHANNEL 3 DMA MODE -------------\r\n");
	
	/* ---- Channel 3: DMA continuous ---- */
	printf("------------- DMA CONT Test: START TEST I2C CHANNEL 3 -------------\r\n");
	i2c_instance_ctrl_t g_i2c_device_ctrl_3c;
	i2c_master_cfg_t g_i2c_device_cfg_3c =
	{
		.channel = 3,
		.rate = I2C_MASTER_RATE_FAST,
		.slave = MAX96726A_1,
		.addr_mode = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_cont = true,
		.p_context = &g_i2c_device_ctrl_3c,
		.dmac_unit = SYS_DMAC2,
		.dmac_channel = DMAC_CH4,
		.dmac_irq_id = INTID_SYSDMA2_CH4
	};

	/* Register address 0x002F (INTR8..INTR11) */
	Addr = 0x2F;
	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;

	if ((R_I2C_Open(&g_i2c_device_ctrl_3c, &g_i2c_device_cfg_3c) != 0) ||
	(R_I2C_CallbackSet(&g_i2c_device_ctrl_3c, (void *)i2cUserCallback, &g_i2c_device_ctrl_3c, NULL) != 0))
	{
		printf("Error: Cannot open I2C3 (DMA cont)\n");
		g_tc7_dma_cont = false;
	}
	else
	{
		/* [TEST] Read the original 4 bytes (PIO): 0x2F 0x30 0x31 0x32 */
		R_I2C_Write(&g_i2c_device_ctrl_3c, send_byte, no_bytes, false);
		R_I2C_Read(&g_i2c_device_ctrl_3c, default_cont, 4, false);
		printf("DEFAULT VALUE: 0x%x 0x%x 0x%x 0x%x\r\n", default_cont[0], default_cont[1], default_cont[2], default_cont[3]);

		/* [DMA_CONT] */
		/* Write 2 units, 1 unit = register address (2 bytes) + data (2 bytes) */
		/* Unit 0 -> 0x2F = TEST_INTR8, 0x30 = default_cont[1]  (0x30 is read only, so the write is ignored)
		 * Unit 1 -> 0x31 = TEST_INTR10, 0x32 = default_cont[3] (0x32 is read only, so the write is ignored) */
		cont_tx[0] = 0x00; cont_tx[1] = 0x2F; cont_tx[2] = TEST_INTR8; cont_tx[3] = default_cont[1];    /* unit 0: 0x2F, 0x30 */
		cont_tx[4] = 0x00; cont_tx[5] = 0x31; cont_tx[6] = TEST_INTR10; cont_tx[7] = default_cont[3];   /* unit 1: 0x31, 0x32 */
		
		printf("WRITE DATA (DMA CONT)\r\n");
		if ((R_I2C_WriteContinuous(&g_i2c_device_ctrl_3c, cont_tx, 4, 2) != 0) ||
		(xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
			/* Only needed when the transfer fails (timeout, error, ...): stop the running transfer, then a new transfer can be started. */
			R_I2C_Abort(&g_i2c_device_ctrl_3c);
		}

		memset(cont_rx, 0, sizeof(cont_rx));
		/* [DMA_CONT] */
		/* Read back 4 bytes (1 unit of 4 bytes or 2 units of 2 bytes both read the same data here). 
		 * Set the register address by PIO first */
		R_I2C_Write(&g_i2c_device_ctrl_3c, send_byte, no_bytes, false);
		if ((R_I2C_ReadContinuous(&g_i2c_device_ctrl_3c, cont_rx, 2, 2) == 0) &&
		(xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE) && (transfer_success == true))
		{
			R_UTILS_ReadMemForDMA(cont_rx, sizeof(cont_rx));
		}
		printf("READ DATA AFTER WRITE (DMA CONT): 0x%x 0x%x 0x%x 0x%x\r\n", cont_rx[0], cont_rx[1], cont_rx[2], cont_rx[3]);

		/* 0x2F and 0x31 = written values. 0x30 and 0x32 are read only = unchanged */
		if ((cont_rx[0] == TEST_INTR8) && (cont_rx[1] == default_cont[1]) &&
		(cont_rx[2] == TEST_INTR10) && (cont_rx[3] == default_cont[3])) 
		{
			printf(">>> TEST OK <<<\r\n");
		} 
		else 
		{
			printf(">>> TEST FAILED <<<\r\n");
			g_tc7_dma_cont = false;
		}

		/* [TEST] Restore the original values (PIO) */
		write_data[0] = 0x00; write_data[1] = 0x2F; write_data[2] = default_cont[0];
		R_I2C_Write(&g_i2c_device_ctrl_3c, write_data, sizeof(write_data), false);
		write_data[0] = 0x00; write_data[1] = 0x31; write_data[2] = default_cont[2];
		R_I2C_Write(&g_i2c_device_ctrl_3c, write_data, sizeof(write_data), false);

		R_I2C_Close(&g_i2c_device_ctrl_3c);
	}
	printf("------------- END DMA CONT Test I2C CHANNEL 3 -------------\r\n");

	#endif

	/* ---- Channel 4: DMA, 16-bit register address ---- */
	/* ---- Channel 4: DMA continuous ---- */
	printf("------------- DMA CONT Test: START TEST I2C CHANNEL 4 -------------\r\n");
	i2c_instance_ctrl_t g_i2c_device_ctrl_4c;
	i2c_master_cfg_t g_i2c_device_cfg_4c =
	{
		.channel = 4,
		.rate = I2C_MASTER_RATE_FAST,
		.slave = MAX96726A_2,
		.addr_mode = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_cont = true,
		.p_context = &g_i2c_device_ctrl_4c,
		.dmac_unit = SYS_DMAC2,
		.dmac_channel = DMAC_CH4,
		.dmac_irq_id = INTID_SYSDMA2_CH4
	};

	/* Register address 0x002F (INTR8..INTR11) */
	Addr = 0x2F;
	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;

	if ((R_I2C_Open(&g_i2c_device_ctrl_4c, &g_i2c_device_cfg_4c) != 0) ||
	(R_I2C_CallbackSet(&g_i2c_device_ctrl_4c, (void *)i2cUserCallback, &g_i2c_device_ctrl_4c, NULL) != 0))
	{
		printf("Error: Cannot open I2C4 (DMA cont)\n");
		g_tc7_dma_cont = false;
	}
	else
	{
		/* [TEST] Read the original 4 bytes (PIO): 0x2F 0x30 0x31 0x32 */
		R_I2C_Write(&g_i2c_device_ctrl_4c, send_byte, no_bytes, false);
		R_I2C_Read(&g_i2c_device_ctrl_4c, default_cont, 4, false);
		printf("DEFAULT VALUE: 0x%x 0x%x 0x%x 0x%x\r\n", default_cont[0], default_cont[1], default_cont[2], default_cont[3]);

		/* [DMA_CONT] */
		/* Write 2 units, 1 unit = register address (2 bytes) + data (2 bytes) */
		/* Unit 0 -> 0x2F = TEST_INTR8, 0x30 = default_cont[1]  (0x30 is read only, so the write is ignored)
		 * Unit 1 -> 0x31 = TEST_INTR10, 0x32 = default_cont[3] (0x32 is read only, so the write is ignored) */
		cont_tx[0] = 0x00; cont_tx[1] = 0x2F; cont_tx[2] = TEST_INTR8; cont_tx[3] = default_cont[1];    /* unit 0: 0x2F, 0x30 */
		cont_tx[4] = 0x00; cont_tx[5] = 0x31; cont_tx[6] = TEST_INTR10; cont_tx[7] = default_cont[3];   /* unit 1: 0x31, 0x32 */
		
		printf("WRITE DATA (DMA CONT)\r\n");
		if ((R_I2C_WriteContinuous(&g_i2c_device_ctrl_4c, cont_tx, 4, 2) != 0) ||
		(xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
			/* Only needed when the transfer fails (timeout, error, ...): stop the running transfer, then a new transfer can be started. */
			R_I2C_Abort(&g_i2c_device_ctrl_4c);
		}

		memset(cont_rx, 0, sizeof(cont_rx));
		/* [DMA_CONT] */
		/* Read back 4 bytes (1 unit of 4 bytes or 2 units of 2 bytes both read the same data here). 
		 * Set the register address by PIO first */
		R_I2C_Write(&g_i2c_device_ctrl_4c, send_byte, no_bytes, false);
		if ((R_I2C_ReadContinuous(&g_i2c_device_ctrl_4c, cont_rx, 2, 2) == 0) &&
		(xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE) && (transfer_success == true))
		{
			R_UTILS_ReadMemForDMA(cont_rx, sizeof(cont_rx));
		}
		printf("READ DATA AFTER WRITE (DMA CONT): 0x%x 0x%x 0x%x 0x%x\r\n", cont_rx[0], cont_rx[1], cont_rx[2], cont_rx[3]);

		/* 0x2F and 0x31 = written values. 0x30 and 0x32 are read only = unchanged */
		if ((cont_rx[0] == TEST_INTR8) && (cont_rx[1] == default_cont[1]) &&
		(cont_rx[2] == TEST_INTR10) && (cont_rx[3] == default_cont[3])) 
		{
			printf(">>> TEST OK <<<\r\n");
		} 
		else 
		{
			printf(">>> TEST FAILED <<<\r\n");
			g_tc7_dma_cont = false;
		}

		/* [TEST] Restore the original values (PIO) */
		write_data[0] = 0x00; write_data[1] = 0x2F; write_data[2] = default_cont[0];
		R_I2C_Write(&g_i2c_device_ctrl_4c, write_data, sizeof(write_data), false);
		write_data[0] = 0x00; write_data[1] = 0x31; write_data[2] = default_cont[2];
		R_I2C_Write(&g_i2c_device_ctrl_4c, write_data, sizeof(write_data), false);

		R_I2C_Close(&g_i2c_device_ctrl_4c);
	}
	printf("------------- END DMA CONT Test I2C CHANNEL 4 -------------\r\n");


	printf("------------- DMA Test: START TEST I2C CHANNEL 4 DMA MODE -------------\r\n");
	i2c_instance_ctrl_t g_i2c_device_ctrl_4d;
	i2c_master_cfg_t g_i2c_device_cfg_4d =
	{
		.channel = 4,
		.rate = I2C_MASTER_RATE_FAST,
		.slave = MAX96726A_2,
		.addr_mode = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_single = true,
		.p_context = &g_i2c_device_ctrl_4d,
		.dmac_unit = SYS_DMAC2,
		.dmac_channel = DMAC_CH4,
		.dmac_irq_id = INTID_SYSDMA2_CH4
	};
	uint8_t rx[3] = {0};          /* DMA read needs at least 3 bytes */
	uint8_t default_dma = 0;

	Addr = 0x31;
	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;
	write_data[0] = send_byte[0];
	write_data[1] = send_byte[1];

	if ((R_I2C_Open(&g_i2c_device_ctrl_4d, &g_i2c_device_cfg_4d) != 0) ||
		(R_I2C_CallbackSet(&g_i2c_device_ctrl_4d, (void *)i2cUserCallback, &g_i2c_device_ctrl_4d, NULL) != 0))
	{
		printf("Error: Cannot open I2C4 (DMA)\n");
		g_tc5_dma_16bit = false;
		g_tc6_multi_ok = false;
	}
	else
	{
		/* Read the original value by DMA */
		R_I2C_Write(&g_i2c_device_ctrl_4d, send_byte, no_bytes, false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			g_tc5_dma_16bit = false;
		}

		R_I2C_Read(&g_i2c_device_ctrl_4d, rx, sizeof(rx), false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE) && (transfer_success == true))
			R_UTILS_ReadMemForDMA(rx, sizeof(rx));
		else
			g_tc5_dma_16bit = false;
			
		default_dma = rx[0];
		printf("DEFAULT VALUE (DMA): 0x%x\r\n", default_dma);

		/* Write 0xA2 by DMA */
		printf("WRITE DATA (DMA)\r\n");
		write_data[2] = 0xa2;
		R_I2C_Write(&g_i2c_device_ctrl_4d, write_data, sizeof(write_data), 0);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
			/* Only needed when the transfer fails (timeout, error, ...): stop the running transfer, then a new transfer can be started. */
			R_I2C_Abort(&g_i2c_device_ctrl_4d);
		}

		/* Read back by DMA */
		R_I2C_Write(&g_i2c_device_ctrl_4d, send_byte, no_bytes, false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
		}

		rx[0] = 0;
		R_I2C_Read(&g_i2c_device_ctrl_4d, rx, sizeof(rx), false);
		if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE) && (transfer_success == true))
			R_UTILS_ReadMemForDMA(rx, sizeof(rx));
		printf("READ DATA AFTER WRITE (DMA): 0x%x\r\n", rx[0]);

		if (rx[0] == 0xa2) {
			printf(">>> TEST OK <<<\r\n");
		} else {
			printf(">>> TEST FAILED <<<\r\n");
			g_tc5_dma_16bit = false;
			g_tc6_multi_ok = false;
		}

		/* Restore the original value by DMA */
		write_data[2] = default_dma;
		R_I2C_Write(&g_i2c_device_ctrl_4d, write_data, sizeof(write_data), 0);
		xSemaphoreTake(xI2C_Semaphore, TIMEOUT);

		R_I2C_Close(&g_i2c_device_ctrl_4d);
	}
	printf("------------- END TEST I2C CHANNEL 4 DMA MODE -------------\r\n");

	/* Coding for channel 4*/
	i2c_instance_ctrl_t g_i2c_device_ctrl_4;
	i2c_master_cfg_t        g_i2c_device_cfg_4 =
	{
		.channel       = 4,
		.rate          = I2C_MASTER_RATE_FAST,
		.slave         = MAX96726A_2,
		.addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
		.p_callback    = NULL,     // Callback
		.p_context     = &g_i2c_device_ctrl_4,
	};

	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_4.channel);
	R_I2C_Open(&g_i2c_device_ctrl_4, &g_i2c_device_cfg_4);

	Addr = 0x31;
	send_byte[0] = Addr >> 8;
	send_byte[1] = Addr & 0xff;
	write_data[0] = send_byte[0];
	write_data[1] = send_byte[1];

	R_I2C_Write(&g_i2c_device_ctrl_4, &send_byte[0], no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_4, default_value, sizeof(default_value), false);
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	printf("WRITE DATA \r\n");
	write_data[0] = send_byte[0];   // MSB of address
	write_data[1] = send_byte[1];   // LSB of address
	write_data[2] = 0xa2;            // Data to write
	R_I2C_Write(&g_i2c_device_ctrl_4, write_data, sizeof(write_data), 0);
	printf("WRITE DONE\r\n");

	/* Read back to verify */
	R_I2C_Write(&g_i2c_device_ctrl_4, &send_byte[0], no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_4, result, sizeof(result), false);
	printf("READ DATA AFTER WRITE: 0x%x\t", result[0]);
	printf("\r\n");

	if (result[0] == write_data[2]) {
		printf(">>> TEST OK <<<\r\n");
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc3_pio_16bit = false;
		g_tc6_multi_ok = false;
	}


	write_data[2] = default_value[0];
	R_I2C_Write(&g_i2c_device_ctrl_4, write_data, sizeof(write_data), 0);

	/* Read again to confirm restore */
	R_I2C_Write(&g_i2c_device_ctrl_4, send_byte, no_bytes, false);
	R_I2C_Read(&g_i2c_device_ctrl_4, default_value, sizeof(default_value), false);
	printf("DEFAULT VALUE: 0x%x\t", default_value[0]);
	printf("\r\n");

	R_I2C_Close(&g_i2c_device_ctrl_4);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_4.channel);

	/* Device driver part for channel 5 */
	i2c_instance_ctrl_t g_i2c_device_ctrl_5;
	i2c_master_cfg_t        g_i2c_device_cfg_5 =
	{
		.channel       = 5,
		.rate          = I2C_MASTER_RATE_FAST,
		.slave         = PTN3222,
		.addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
		.p_callback    = NULL,     // Callback
		.p_context     = &g_i2c_device_ctrl_5,
	};
	send_data[0] = 0x02;
	send_data[1] = 0x40;

	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_5.channel);
	R_I2C_Open(&g_i2c_device_ctrl_5, &g_i2c_device_cfg_5);

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_5, 0x02, default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	printf("WRITE DATA \r\n");
	R_I2C_Write(&g_i2c_device_ctrl_5, send_data, sizeof(send_data), 0);
	printf("WRITE DONE\r\n");

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_5, 0x02, (uint8_t *)&result, sizeof(result));
	printf("READ DATA: ");
	for (uint8_t i = 0; i < sizeof(result); i++)
		printf("0x%x\t", result[i]);
	printf("\r\n");

	if (result[0] == send_data[1]) {
		printf(">>> TEST OK <<<\r\n");
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc6_multi_ok = false;
	}

	restore_data[0] = 0x02;
	restore_data[1] = default_value[0];
	R_I2C_Write(&g_i2c_device_ctrl_5, restore_data, sizeof(restore_data), 0);
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_5, 0x02, default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	R_I2C_Close(&g_i2c_device_ctrl_5);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_5.channel);

	////////////////////////////////////////////////////////////////////////////////////////////////////////

	/* ---- Channel 6: DMA continuous, 8-bit register address ---- */
	printf("------------- DMA CONT Test: START TEST I2C CHANNEL 6 -------------\r\n");
	i2c_instance_ctrl_t g_i2c_device_ctrl_6c;
	i2c_master_cfg_t g_i2c_device_cfg_6c =
	{
		.channel = 6,
		.rate = I2C_MASTER_RATE_FAST,
		.slave = RC21214,
		.addr_mode = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_cont = true,
		.p_context = &g_i2c_device_ctrl_6c,
		.dmac_unit = SYS_DMAC2,
		.dmac_channel = DMAC_CH4,
		.dmac_irq_id = INTID_SYSDMA2_CH4
	};
	uint8_t reg_fc = RC21214_REG_ADDR; /* 0xFC */

	if ((R_I2C_Open(&g_i2c_device_ctrl_6c, &g_i2c_device_cfg_6c) != 0) ||
	(R_I2C_CallbackSet(&g_i2c_device_ctrl_6c, (void *)i2cUserCallback, &g_i2c_device_ctrl_6c, NULL) != 0))
	{
		printf("Error: Cannot open I2C6 (DMA cont)\n");
		g_tc7_dma_cont = false;
	}
	else
	{
		/* [TEST] Read the original 4 bytes (ReadRegMap: write the register address, repeated START, read) */
		R_I2C_ReadRegMap(&g_i2c_device_ctrl_6c, reg_fc, default_cont, 4);
		printf("DEFAULT VALUE: 0x%x 0x%x 0x%x 0x%x\r\n", default_cont[0], default_cont[1], default_cont[2], default_cont[3]);

		/* [DMA_CONT] Write 1 unit = register address (1 byte) + data (3 bytes): 0xFC, 0xFD, 0xFE = 0x00 0x01 0x00 */
		cont_tx[0] = 0xFC; cont_tx[1] = 0x00; cont_tx[2] = 0x01; cont_tx[3] = 0x00;
		printf("WRITE DATA (DMA CONT)\r\n");
		if (R_I2C_WriteContinuous(&g_i2c_device_ctrl_6c, cont_tx, 4, 1) != 0)
		{
			printf("Error: Cannot start the transfer\n");
		}
		else if ((xSemaphoreTake(xI2C_Semaphore, TIMEOUT) != pdTRUE) || (transfer_success == false))
		{
			printf("Error: Transfer failed or timeout\n");
		}

		/* [TEST] Read back with ReadRegMap. R_I2C_ReadContinuous is not used on this slave, seems that this slave only support repeated start */
		memset(cont_rx, 0xEE, sizeof(cont_rx));
		R_I2C_ReadRegMap(&g_i2c_device_ctrl_6c, reg_fc, cont_rx, 4);
		printf("READ DATA AFTER WRITE: 0x%x 0x%x 0x%x 0x%x\r\n", cont_rx[0], cont_rx[1], cont_rx[2], cont_rx[3]);

		/* 0xFC..0xFE = the written values, 0xFF = unchanged */
		if ((cont_rx[0] == 0x00) && (cont_rx[1] == 0x01) && (cont_rx[2] == 0x00) && (cont_rx[3] == default_cont[3]))
		{
			printf(">>> TEST OK <<<\r\n");
		}
		else
		{
			printf(">>> TEST FAILED <<<\r\n");
			g_tc7_dma_cont = false;
		}

		/* [TEST] Restore the original values of 0xFC..0xFE (PIO) */
		restore_data_dma[0] = 0xFC;
		memcpy(&restore_data_dma[1], default_cont, 3);
		R_I2C_Write(&g_i2c_device_ctrl_6c, restore_data_dma, 4, false);

		R_I2C_Close(&g_i2c_device_ctrl_6c);
	}
	printf("------------- END DMA CONT Test I2C CHANNEL 6 -------------\r\n");

	/* Device driver part for channel 6*/
	i2c_instance_ctrl_t g_i2c_device_ctrl_6;
	i2c_master_cfg_t g_i2c_device_cfg_6 =
	{
		.channel       = 6,
		.rate          = I2C_MASTER_RATE_FAST,
		.slave         = RC21214,
		.addr_mode     = I2C_MASTER_ADDR_MODE_7BIT,
		.dma_single    = true,
		.p_context     = &g_i2c_device_ctrl_6,
		.dmac_unit     = SYS_DMAC2,
		.dmac_channel  = DMAC_CH4,
		.dmac_irq_id   = INTID_SYSDMA2_CH4
	};

	printf("------------- DMA Test: START TEST I2C CHANNEL %d DMA MODE -------------\r\n", g_i2c_device_cfg_6.channel);
	/* Open I2C */
	if (R_I2C_Open(&g_i2c_device_ctrl_6, &g_i2c_device_cfg_6) != 0)
	{
		printf("Error: Cannot open I2C%d\n", g_i2c_device_cfg_6.channel);
		g_tc1_init_ok = false;
		for (;;) {};
	}

	/* Set interrupt I2C */
	if (R_I2C_CallbackSet(&g_i2c_device_ctrl_6, (void *)i2cUserCallback, &g_i2c_device_ctrl_6, NULL) != 0)
	{
		printf("Error: Interrupt callback set failed for I2C%d\n", g_i2c_device_cfg_6.channel);
		for (;;) {};
	}

	/* Read default value */
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_6, send_data_dma[0], default_value_dma, sizeof(default_value_dma));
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
		}
		else 
		{
			printf("ERROR: I2C%d transfer failed\n", g_i2c_device_cfg_6.channel);
			for (;;) {};
		}
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_6.channel);
	}

	/* Write data */
	printf("WRITE DATA\r\n");
	R_I2C_Write(&g_i2c_device_ctrl_6, send_data_dma, sizeof(send_data_dma), 0);
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		printf("WRITE %s\r\n", transfer_success ? "DONE" : "FAILED");
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_6.channel);
	}

	/* Read again to check write OK or not */
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_6, send_data_dma[0], (uint8_t *)&result_dma, sizeof(result_dma));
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
			printf("ERROR: I2C%d transfer failed\n", g_i2c_device_cfg_6.channel);
			for (;;) {};
		}
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_6.channel);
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
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc4_dma_8bit = false;
		g_tc6_multi_ok = false;
	}

	/* Restore default value */
	restore_data_dma[0] = RC21214_REG_ADDR; // Register address
	restore_data_dma[1] = default_value_dma[0];
	restore_data_dma[2] = default_value_dma[1];
	restore_data_dma[3] = default_value_dma[2];
	restore_data_dma[4] = default_value_dma[3];
	printf("RESTORING ORIGINAL VALUES...\r\n");
	R_I2C_Write(&g_i2c_device_ctrl_6, restore_data_dma, sizeof(restore_data_dma), 0);
	if (xSemaphoreTake(xI2C_Semaphore, TIMEOUT) == pdTRUE)
	{
		printf("WRITE RESTORE VALUE DONE\n");
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_6.channel);
	}

	/* Print restore value */
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_6, send_data_dma[0], default_value_dma, sizeof(default_value_dma));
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
			printf("ERROR: I2C%d transfer failed\n", g_i2c_device_cfg_6.channel);
			for (;;) {};
		}
	}
	else
	{
		printf("ERROR: I2C%d semaphore TIMEOUT\n", g_i2c_device_cfg_6.channel);
	}

	/* Close instance */
	R_I2C_Close(&g_i2c_device_ctrl_6);
	printf("------------- DMA-TEST: END TEST I2C CHANNEL %d DMA MODE -------------\r\n", g_i2c_device_cfg_6.channel);

	/* Device driver part for channel 6 (PIO) */
	i2c_instance_ctrl_t g_i2c_device_ctrl_6p;
	i2c_master_cfg_t g_i2c_device_cfg_6p =
	{
		.channel    = 6,
		.rate       = I2C_MASTER_RATE_FAST,
		.slave      = RC21214,
		.addr_mode  = I2C_MASTER_ADDR_MODE_7BIT,
		.p_callback = NULL, // Callback
		.p_context  = &g_i2c_device_ctrl_6p,
	};
	send_data[0] = RC21214_REG_ADDR + 1;   /* Register 0xFD */
	send_data[1] = 0x01;                   /* Same value as the DMA test writes to 0xFD */

	printf("------------- PIO Test: START TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_6p.channel);
	R_I2C_Open(&g_i2c_device_ctrl_6p, &g_i2c_device_cfg_6p);

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_6p, send_data[0], default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	printf("WRITE DATA \r\n");
	R_I2C_Write(&g_i2c_device_ctrl_6p, send_data, sizeof(send_data), 0);
	printf("WRITE DONE\r\n");

	R_I2C_ReadRegMap(&g_i2c_device_ctrl_6p, send_data[0], result, sizeof(result));
	printf("READ DATA: ");
	for (uint8_t i = 0; i < sizeof(result); i++)
		printf("0x%x\t", result[i]);
	printf("\r\n");

	if (result[0] == send_data[1]) {
		printf(">>> TEST OK <<<\r\n");
	} else {
		printf(">>> TEST FAILED <<<\r\n");
		g_tc6_multi_ok = false;
	}

	/* Restore original value */
	restore_data[0] = send_data[0];
	restore_data[1] = default_value[0];
	R_I2C_Write(&g_i2c_device_ctrl_6p, restore_data, sizeof(restore_data), 0);
	R_I2C_ReadRegMap(&g_i2c_device_ctrl_6p, send_data[0], default_value, sizeof(default_value));
	printf("DEFAULT VALUE: ");
	for (uint8_t i = 0; i < sizeof(default_value); i++)
		printf("0x%x\t", default_value[i]);
	printf("\r\n");

	R_I2C_Close(&g_i2c_device_ctrl_6p);
	printf("------------- END TEST I2C CHANNEL %d -------------\r\n", g_i2c_device_cfg_6p.channel);
	

	/* Delete semaphore */
	vSemaphoreDelete(xI2C_Semaphore);

	vPrintTestSummary();
	printf("------------- End -------------\r\n");
	printf("<APP_END>\n");
	for( ;; )
	{
	};
}

static void vPrintTestSummary( void )
{
	printf("\r\n===================== TEST SUMMARY =====================\r\n");
	printf("TC1: Init i2c channel (PIO/DMA)\r\n"
		   "TC1 Result: %s\r\n", g_tc1_init_ok   ? "Passed" : "Failed");
	printf("TC2: Write/Read 8-bit register (PIO)\r\n"
		   "TC2 Result: %s\r\n", g_tc2_pio_8bit  ? "Passed" : "Failed");
	printf("TC3: Write/Read 16-bit register (PIO)\r\n"
		   "TC3 Result: %s\r\n", g_tc3_pio_16bit ? "Passed" : "Failed");
	printf("TC4: Write/Read 8-bit register (DMA)\r\n"
		   "TC4 Result: %s\r\n", g_tc4_dma_8bit  ? "Passed" : "Failed");
	printf("TC5: Write/Read 16-bit register (DMA)\r\n"
		   "TC5 Result: %s\r\n", g_tc5_dma_16bit ? "Passed" : "Failed");
	printf("TC6: Multi channel\r\n"
		   "TC6 Result: %s\r\n", g_tc6_multi_ok  ? "Passed" : "Failed");
	printf("TC7: DMA continuous write/read (ch3, ch4, ch6)\r\n"
		   "TC7 Result: %s\r\n", g_tc7_dma_cont ? "Passed" : "Failed");
	printf("==========================================================\r\n\r\n");
}

/*-----------------------------------------------------------*/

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

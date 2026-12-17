/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include "interrupts.h"
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "state-manager/r_clock_domain_id.h"
#include "state-manager/r_state_manager.h"
#include "dmac/dmac_common.h"
#include "i2c/r_i2c.h"
#include "r_i2c_regs.h"
#include "r_i2c_private.h"
#include "arm_generic_timer.h"
#include "rcar_utils.h"

/* Logging Function include. */
#include "logging_stack.h"

/* ==================== DEFINES ==================== */
#define I2C_OPEN                                (0x00000001ULL)
#define DMA_BUFFER_START_OFFSET                 1  ///< DMA buffer start offset (after PIO byte)
#define MAX_I2C_UNITS                           7
#define MAX_DMAC_UNITS                          4
#define ICMAR_MASK_READ                         ((uint32_t)0xFF)
#define ICMAR_MASK_WRITE                        ((uint32_t)0xFE)
#define ICMSR_MASK                              ((uint32_t)0x7F)
#define ICMCR_CLEAR                             ((uint32_t)0x80)
#define R_I2C_EVENT_TIMEOUT_COUNT_FOR_50MS      (GENERIC_TIMER_CLK / 20UL) /* 50 ms (Clock * 50 / 1000)*/
#define R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS   (GENERIC_TIMER_CLK / 2UL)  /* 500 ms */
#define I2C_INVALID_ADDR                        0x0
#define I2C_DMA_MIN_READ_BYTES                  (3U)
#define I2C_DMA_MIN_WRITE_BYTES                 (2U)

/* DMA continuous transmit, ICDMAER = H'XX00YY81 */
#define I2C_CONT_TMDMACE         ((uint32_t)1UL << 7)                           /* bit 7 */
#define I2C_CONT_TMDMATSZ(n)     (((uint32_t)(n) & 0xFFUL) << 8)    /* YY: bytes per unit */
#define I2C_CONT_MDMACTSZ(n)     (((uint32_t)(n) & 0xFFUL) << 24)   /* XX: number of units - 1, same value of DMACHCRB.DCNT[7:0] */
#define I2C_CONT_MAX_UNIT_BYTES  (255U)
#define I2C_CONT_MAX_UNIT_COUNT  (255U)                             /* rDmacDescCfg_t.mDescCount is uint8_t */

/* Round the address up to the next multiple of 16 (the DMAC needs each descriptor on a 16-byte boundary).
 * Example: 0x1003 -> 0x1010, 0x1010 -> 0x1010 */
#define I2C_ALIGN_UP_16(addr)    ((((uintptr_t)(addr) + 15U) / 16U) * 16U)

#define I2C_CONT_RMDMACE       ((uint32_t)1UL << 6)                                   /* bit 6 */
#define I2C_CONT_RMDMATSZ(n)   (((uint32_t)(n) & 0xFFUL) << 16)             /* YY: bytes per unit */

/* Driver-private DMA IRQ resources */
typedef struct st_i2c_dma_irq 
{
    rDmacIrqCfg_t dmac_irq_cfg;      /* Must be the first member because its address matches the malloc struct and is used for free() */
    Context_t     dmac_irq_context;  /* IRQ argument for DMAC InterruptHandler driver */

    /* Continuous mode only. Kept between calls, grown when a call needs more, free in R_I2C_Close() */
    rDmacDescMemCfg_t *p_desc;            /* Descriptor table, 16-byte aligned */
    void              *p_desc_raw;        /* What pvPortMalloc returned, for vPortFree */
    uint32_t           desc_count;        /* Number of descriptors p_desc can hold */
    volatile bool      busy;              /* A DMA transfer is running */
} i2c_dma_irq_t;


/* ==================== STATIC FUNCTION PROTOTYPES ==================== */
/* Helper functions */
static int32_t  loc_WaitMsrEvent(r_i2c_Unit_t Unit, uint32_t EventMask, uint64_t event_timeout_counts);
static int32_t loc_ReadCommon(r_i2c_Unit_t Unit, uint32_t SlaveAddr, uint8_t *Bytes, uint32_t NumBytes, uint64_t event_timeout_counts);
static int32_t rcar_dma_request_id(r_i2c_Unit_t Unit, bool is_read);
static int32_t rcar_i2c_reset_unit(r_i2c_Unit_t Unit);
static uintptr_t rcar_i2c_get_reg_base(r_i2c_Unit_t I2cUnit);
static int recover_bus(r_i2c_Unit_t Unit, uint64_t recovery_count);
static int rcar_i2c_clock_rate_set(i2c_instance_ctrl_t *p_instance_ctrl);

/* DMA functions */
static void rcar_i2c_dma_callback(void *p_context);
static int  rcar_i2c_dma_setup_transfer(i2c_instance_ctrl_t *p_instance_ctrl);
static int  rcar_i2c_dma_deinit(i2c_instance_ctrl_t * p_instance_ctrl);
static void rcar_i2c_dma_free(i2c_instance_ctrl_t * p_instance_ctrl);
static bool rcar_i2c_use_dma(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t bytes, uint32_t min_bytes);
static void rcar_i2c_pio_irq_mask(i2c_instance_ctrl_t *p_instance_ctrl);
static int  rcar_i2c_pio_irq_restore(i2c_instance_ctrl_t *p_instance_ctrl);


/* Interrupt functions */
static void rcar_i2c_isr(void * const p_context);
static void rcar_i2c_irq_recv(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t msr);
static void rcar_i2c_irq_send(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t msr);
static int  rcar_i2c_irq_disable(r_i2c_Unit_t Unit);
static int  rcar_i2c_irq_handler(i2c_instance_ctrl_t *p_instance_ctrl);

/* Core I2C functions */
static int      RCar_I2C_Init(i2c_instance_ctrl_t *p_instance_ctrl);
static int      RCar_I2C_Close(i2c_instance_ctrl_t *p_instance_ctrl);
static int32_t  RCar_I2C_Write(i2c_instance_ctrl_t *p_instance_ctrl, uint8_t *Bytes, uint32_t NumBytes);
static int32_t  RCar_I2C_Read(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t SlaveAddr, uint8_t *Bytes, uint32_t NumBytes, uint64_t event_timeout_counts);
static int32_t  RCar_I2C_ReadRegMap(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t SlaveReg, uint8_t *Bytes, uint32_t NumBytes);
static int      RCar_I2C_InterruptSetUp(r_i2c_Unit_t Unit, IrqHandlerFn handler, void *ctx);

/* Utility functions */
static int i2c_abort_seq_master(i2c_instance_ctrl_t * const p_instance_ctrl);

/* DMA continous */
static void rcar_i2c_dma_continuous_callback(void *p_context);
static void rcar_i2c_continuous_irq(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t msr);
static void rcar_i2c_continuous_finish(i2c_instance_ctrl_t *p_instance_ctrl, i2c_master_event_t event);
static int  rcar_i2c_continuous_desc_prepare(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t unit_count);
static int  rcar_i2c_continuous_setup_dma(i2c_instance_ctrl_t *p_instance_ctrl, uint8_t *p_buf, uint32_t unit_bytes,
                                    uint32_t unit_count, rDmacDescCfg_t *p_desc_cfg);
static i2c_dma_irq_t *rcar_i2c_get_dma_irq_struct(i2c_instance_ctrl_t const *p_instance_ctrl);


int R_I2C_Open(i2c_master_ctrl_t * const p_ctrl, i2c_master_cfg_t const * const p_cfg) 
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;

    /* Record the configuration on the device for use later */
    p_instance_ctrl->p_cfg             = p_cfg;
    p_instance_ctrl->rate              = p_cfg->rate;
    p_instance_ctrl->slave             = p_cfg->slave;
    p_instance_ctrl->addr_mode         = p_cfg->addr_mode;
    p_instance_ctrl->dma_single        = p_cfg->dma_single;
    p_instance_ctrl->dma_cont          = p_cfg->dma_cont;
    p_instance_ctrl->p_callback        = p_cfg->p_callback;
    p_instance_ctrl->p_context         = p_cfg->p_context;
    p_instance_ctrl->p_callback_memory = NULL;

    p_instance_ctrl->p_buff    = NULL;
    p_instance_ctrl->total     = 0U;
    p_instance_ctrl->remain    = 0U;
    p_instance_ctrl->loaded    = 0U;
    p_instance_ctrl->restart   = false;
    p_instance_ctrl->err       = false;
    p_instance_ctrl->restarted = false;
    p_instance_ctrl->open      = 0U;
    p_instance_ctrl->event_timeout_counts = R_I2C_EVENT_TIMEOUT_COUNT_FOR_50MS;
    /* For DMA only */
    p_instance_ctrl->p_dmac_handle_irq = NULL;

    int ret = RCar_I2C_Init(p_instance_ctrl);
    if (ret != 0)
    {
        return ret;
    }

    p_instance_ctrl->open = I2C_OPEN;
    return 0;
}

int R_I2C_Close(i2c_master_ctrl_t * const p_ctrl) 
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;
    int ret = 0;

    /* The device is now considered closed */
    if (p_instance_ctrl->p_cfg != NULL) 
    {
        i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);   /* NULL for PIO */

        if ((p_dma != NULL) && (p_dma->busy == true)) /* If I2C DMA transaction still run, abort this transaction */
        {
            if (i2c_abort_seq_master(p_instance_ctrl) != 0)
            {
                ret = -1;
            }
        }

        if (RCar_I2C_Close(p_instance_ctrl) != 0)
        {
            return -1;
        }
    }

    /* Mark the device as closed */
    p_instance_ctrl->open = 0U;

    return ret;
}

int R_I2C_Read(i2c_master_ctrl_t * const p_ctrl,
                         uint8_t * const           p_dest,
                         uint32_t const            bytes,
                         bool const                restart) 
{
    (void) restart; // unused parameter.
    int ret;
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;

    if (rcar_i2c_use_dma(p_instance_ctrl, bytes, I2C_DMA_MIN_READ_BYTES))
    {
        i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);

        if (p_dma->busy)
        {
            return -1;   /* previous transfer not finished */
        }

        p_dma->busy = true;
        p_instance_ctrl->read = true;
        p_instance_ctrl->dma_read_done = false;
        p_instance_ctrl->dma_final_phase_read = false;
        ret = RCar_I2C_Read(p_instance_ctrl, p_instance_ctrl->p_cfg->slave, p_dest, bytes, p_instance_ctrl->event_timeout_counts);
        if (ret != 0)
        {
            p_dma->busy = false;
        }
        return ret;
    }

    rcar_i2c_pio_irq_mask(p_instance_ctrl);
    ret = RCar_I2C_Read(p_instance_ctrl, p_instance_ctrl->p_cfg->slave, p_dest, bytes, p_instance_ctrl->event_timeout_counts);
    if (rcar_i2c_pio_irq_restore(p_instance_ctrl) != 0)
    {
        ret = -1;
    }
    return ret;
}

int R_I2C_ReadRegMap(i2c_master_ctrl_t * const p_ctrl,
                    uint32_t const            slave_reg,
                    uint8_t * const           p_dest,
                    uint32_t const            bytes) 
{
    int ret;
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;

    if (rcar_i2c_use_dma(p_instance_ctrl, bytes, I2C_DMA_MIN_READ_BYTES))
    {
        i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);

        if (p_dma->busy)
        {
            return -1;   /* previous transfer not finished */
        }

        p_dma->busy = true;
        p_instance_ctrl->read = true;
        p_instance_ctrl->dma_read_done = false;
        p_instance_ctrl->dma_final_phase_read = false;
        ret = RCar_I2C_ReadRegMap(p_instance_ctrl, slave_reg, p_dest, bytes);
        if (ret != 0)
        {
            p_dma->busy = false;
        }
        return ret;
    }

    rcar_i2c_pio_irq_mask(p_instance_ctrl);
    ret = RCar_I2C_ReadRegMap(p_instance_ctrl, slave_reg, p_dest, bytes);
    if (rcar_i2c_pio_irq_restore(p_instance_ctrl) != 0)
    {
        ret = -1;
    }
    return ret;
}

int R_I2C_Write(i2c_master_ctrl_t * const p_ctrl,
                uint8_t * const           p_src,
                uint32_t const            bytes,
                bool const                restart) 
{
    (void) restart;
    int ret;

    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;
    if (rcar_i2c_use_dma(p_instance_ctrl, bytes, I2C_DMA_MIN_WRITE_BYTES))
    {
        i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);

        if (p_dma->busy)
        {
            return -1;   /* previous transfer not finished */
        }

        p_dma->busy = true;
        p_instance_ctrl->read = false;
        p_instance_ctrl->dma_write_done = false;
        ret = RCar_I2C_Write(p_instance_ctrl, p_src, bytes);
        if (ret != 0)
        {
            p_dma->busy = false;
        }
        return ret;
    }
    
    rcar_i2c_pio_irq_mask(p_instance_ctrl);
    ret = RCar_I2C_Write(p_instance_ctrl, p_src, bytes);
    if (rcar_i2c_pio_irq_restore(p_instance_ctrl) != 0)
    {
        ret = -1;
    }
    return ret;
}

/* Returns as soon as the transfer is started.
 * The result comes in the callback: I2C_MASTER_EVENT_TX_COMPLETE or I2C_MASTER_EVENT_ABORTED.
 * Returns 0 if started, -1 if it cannot start */
int R_I2C_WriteContinuous(i2c_master_ctrl_t * const p_ctrl, uint8_t * const p_src,
                    uint32_t const unit_bytes, uint32_t const unit_count)
{
    i2c_instance_ctrl_t *p_instance_ctrl = (i2c_instance_ctrl_t *)p_ctrl;
    rDmacIrqCfg_t *p_dma;
    rDmacDescCfg_t desc_cfg;
    uintptr_t i2c_base_addr;
    uint32_t val;
    uint64_t start;
    int ret;

    if ((p_instance_ctrl->p_cfg->dma_cont != true) ||
        (unit_bytes < 2U) || (unit_bytes > I2C_CONT_MAX_UNIT_BYTES) ||
        (unit_count < 1U) || (unit_count > I2C_CONT_MAX_UNIT_COUNT))
    {
        return -1;
    }

    i2c_dma_irq_t *p_dma_irq = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);
    if (p_dma_irq->busy)
    {
        return -1;   /* the previous transfer is not finished */
    }

    if (rcar_i2c_continuous_desc_prepare(p_instance_ctrl, unit_count) != 0)
    {
        return -1;
    }

    p_dma_irq->busy = true;

    i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);
    p_dma = p_instance_ctrl->p_dmac_handle_irq;

    p_instance_ctrl->p_buff = p_src;
    p_instance_ctrl->total  = unit_bytes * unit_count;
    p_instance_ctrl->read   = false;

    /* DMAC setting */
    ret = rcar_i2c_continuous_setup_dma(p_instance_ctrl, p_src, unit_bytes, unit_count, &desc_cfg);

    if (ret == 0)
    {
        /* I2C setting */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0U);
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDE_BIT | R_I2C_MAT_BIT);      /* H'09 */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICTXD, p_src[0]);                            /* 1st byte by PIO */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER,
                             I2C_CONT_MDMACTSZ(unit_count - 1U) | I2C_CONT_TMDMATSZ(unit_bytes) |
                             I2C_CONT_TMDMACE | R_I2C_TMDMAE);                                  /* H'XX00YY81 */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR,
                             (p_instance_ctrl->p_cfg->slave << 1) & ICMAR_MASK_WRITE);

        /* The bus must be free */
        start = R_UTILS_GetTimerCounter();
        for (;;)
        {
            uint64_t now = R_UTILS_GetTimerCounter();

            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR);
            if ((val & R_I2C_FSDA_BIT) == 0U)
            {
                break;
            }
            if ((now - start) >= R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS)
            {
                ret = -1;
                break;
            }
        }
    }

    if (ret == 0)
    {
        /* START (MDBS=1, MIE=1, ESG=1). The 1st byte is sent by PIO */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);

        /* 1st byte done (MDE = 1 and MAT = 0). A NACK on the address ends it at once */
        start = R_UTILS_GetTimerCounter();
        for (;;)
        {
            uint64_t now = R_UTILS_GetTimerCounter();

            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR);
            if ((val & R_I2C_MNR_BIT) != 0U)
            {
                ret = -1;
                break;
            }
            if ((val & (R_I2C_MDE_BIT | R_I2C_MAT_BIT)) == R_I2C_MDE_BIT)
            {
                break;
            }
            if ((now - start) >= p_instance_ctrl->event_timeout_counts)
            {
                ret = -1;
                break;
            }
        }
    }

    if (ret == 0)
    {
        /* Enable the NACK interrupt */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDE_BIT | R_I2C_MAT_BIT | R_I2C_MNR_BIT);
        if (RCAR_DMAC_EXEC(p_dma->Unit, p_dma->SubCh, p_dma->p_dma_cfg, &desc_cfg) != 0U)
        {
            ret = -1;
        }
    }

    if (ret == 0)
    {
        return 0;
    }

    /* Could not start: leave the I2C and the DMAC idle */
    LogError(("I2C%d: R_I2C_WriteContinuous failed to start\r\n", p_instance_ctrl->p_cfg->channel));
    (void)RCAR_DMAC_STOP(p_dma->Unit, p_dma->SubCh);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0U);
    (void)recover_bus(p_instance_ctrl->p_cfg->channel, R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS);
    p_instance_ctrl->total = 0U;
    p_dma_irq->busy = false;
    return -1;
}

/* DMA continuous receive, UM 140.3.10.11. unit_count reads of unit_bytes each, from the slave's current register
 * (set it first, e.g. with R_I2C_Write()). Returns 0 if started, -1 if it cannot start.
 * The result comes in the callback: I2C_MASTER_EVENT_RX_COMPLETE or I2C_MASTER_EVENT_ABORTED.
 * p_dest must stay valid until then, and the caller invalidates its cache before reading it */
int R_I2C_ReadContinuous(i2c_master_ctrl_t * const p_ctrl, uint8_t * const p_dest,
                   uint32_t const unit_bytes, uint32_t const unit_count)
{
    i2c_instance_ctrl_t *p_instance_ctrl = (i2c_instance_ctrl_t *)p_ctrl;
    rDmacIrqCfg_t *p_dma;
    rDmacDescCfg_t desc_cfg;
    uintptr_t i2c_base_addr;
    uint32_t val;
    uint64_t start;
    int ret;

    if ((p_instance_ctrl->p_cfg->dma_cont != true) ||
        (unit_bytes < 1U) || (unit_bytes > I2C_CONT_MAX_UNIT_BYTES) ||
        (unit_count < 1U) || (unit_count > I2C_CONT_MAX_UNIT_COUNT))
    {
        return -1;
    }

    i2c_dma_irq_t *p_dma_irq = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);
    if (p_dma_irq->busy)
    {
        return -1;   /* the previous transfer is not finished */
    }

    if (rcar_i2c_continuous_desc_prepare(p_instance_ctrl, unit_count) != 0)
    {
        return -1;
    }

    p_dma_irq->busy = true;

    i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);
    p_dma = p_instance_ctrl->p_dmac_handle_irq;
    p_instance_ctrl->p_buff = p_dest;
    p_instance_ctrl->total = unit_bytes * unit_count;
    p_instance_ctrl->read = true;

    /* DMAC setting */
    ret = rcar_i2c_continuous_setup_dma(p_instance_ctrl, p_dest, unit_bytes, unit_count, &desc_cfg);
    if (ret == 0)
    {
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0U);
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDR_BIT | R_I2C_MAT_BIT);      /* H'03 */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER,
                             I2C_CONT_MDMACTSZ(unit_count - 1U) | I2C_CONT_RMDMATSZ(unit_bytes) |
                             I2C_CONT_RMDMACE | R_I2C_RMDMAE);                                  /* H'XXYY0042 */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR,
                             ((p_instance_ctrl->p_cfg->slave << 1) | 1U) & ICMAR_MASK_READ);

        /* The bus must be free */
        start = R_UTILS_GetTimerCounter();
         for (;;)
        {
            uint64_t now = R_UTILS_GetTimerCounter();

            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR);
            if ((val & R_I2C_FSDA_BIT) == 0U)
            {
                break;
            }
            if ((now - start) >= R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS)
            {
                ret = -1;
                break;
            }
        }
    }

    if (ret == 0)
    {
        /* START (MDBS=1, MIE=1, ESG=1). The 1st byte is received without the DMAC */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);

        /* 1st byte received (MDR = 1 and MAT = 0), it waits in ICRXD for the DMAC.
         * A NACK on the address ends it at once */
        start = R_UTILS_GetTimerCounter();
        for (;;) 
        {
            uint64_t now = R_UTILS_GetTimerCounter();

            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR);
            if ((val & R_I2C_MNR_BIT) != 0U)
            {
                ret = -1;
                break;
            }

            if ((val & (R_I2C_MDR_BIT | R_I2C_MAT_BIT)) == R_I2C_MDR_BIT)
            {
                break;
            }

            if ((now - start) >= p_instance_ctrl->event_timeout_counts)
            {
                ret = -1;
                break;
            }
        } 
    }

    if (ret == 0)
    {
        /* Enable NACK interrupt */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDR_BIT | R_I2C_MAT_BIT | R_I2C_MNR_BIT);
        /* Start DMAC, it reads ICRXD from the 1st byte */
        if (RCAR_DMAC_EXEC(p_dma->Unit, p_dma->SubCh, p_dma->p_dma_cfg, &desc_cfg) != 0U)
        {
            ret = -1;
        }
    }

    if (ret == 0)
    {
        return 0;
    }

    /* Could not start: leave the I2C and the DMAC idle */
    LogError(("I2C%d: R_I2C_ReadContinuous failed to start\r\n", p_instance_ctrl->p_cfg->channel));
    (void)RCAR_DMAC_STOP(p_dma->Unit, p_dma->SubCh);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0U);
    (void)recover_bus(p_instance_ctrl->p_cfg->channel, R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS);
    p_instance_ctrl->total = 0U;
    p_dma_irq->busy = false;
    return -1;
}

int R_I2C_Abort(i2c_master_ctrl_t * const p_ctrl) 
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;
    return i2c_abort_seq_master(p_instance_ctrl);
}

int R_I2C_SlaveAddressSet(i2c_master_ctrl_t * const    p_ctrl,
                        uint32_t const               slave,
                        i2c_master_addr_mode_t const addr_mode) 
{

    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;

    /* Sets the address of the slave device */
    p_instance_ctrl->slave = slave;

    /* Sets the mode of addressing */
    p_instance_ctrl->addr_mode = addr_mode;

    return 0;
}

int R_I2C_CallbackSet(i2c_master_ctrl_t * const          p_ctrl,
                    void (* p_callback) (i2c_master_callback_args_t *),
                    void const * const          p_context,
                    i2c_master_callback_args_t * const p_callback_memory) 
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;
    p_instance_ctrl->p_callback        = p_callback;
    p_instance_ctrl->p_context         = p_context;
    p_instance_ctrl->p_callback_memory = p_callback_memory;

    return 0;
}

int R_I2C_StatusGet(i2c_master_ctrl_t * const p_ctrl, i2c_master_status_t * p_status) 
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;
    p_status->open = (I2C_OPEN == p_instance_ctrl->open);
    return 0;
}

int R_I2C_TimeoutEventSet(i2c_master_ctrl_t * const p_ctrl, uint32_t timeout_ms)
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_ctrl;

    if ((p_instance_ctrl == NULL) || (p_instance_ctrl->open != I2C_OPEN))
    {
        return -1;
    }

    if (timeout_ms == 0U)
    {
        LogError(("[%s] Timeout equal 0 is not valid\n", __func__));
        return -1;
    }

    /* Convert ms to generic timer counts. 64-bit math avoids overflow. */
    p_instance_ctrl->event_timeout_counts = ((uint64_t)GENERIC_TIMER_CLK * (uint64_t)timeout_ms) / 1000ULL;
    LogInfo(("[%s] Event timeout set to %lu ms (~%llu count)\n", __func__, timeout_ms, (unsigned long long)p_instance_ctrl->event_timeout_counts));

    return 0;
}

static int32_t loc_WaitMsrEvent(r_i2c_Unit_t Unit, uint32_t EventMask, uint64_t event_timeout_counts)
{
    uint32_t val;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint64_t start = R_UTILS_GetTimerCounter();

    /* Ignore reserved bits */
    EventMask &= 0x7f;

    for (;;)
    {
        uint64_t now = R_UTILS_GetTimerCounter();

        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7F;
        /* Check if the master has received a NACK response */
        if ((val & R_I2C_MNR_BIT) != (uint32_t)0) 
        {
            return -1;
        }

        if ((val & EventMask) != 0U)
        {
            return 0;
        }

        if ((now  - start) >= event_timeout_counts)
        {
            int recovery_ret = recover_bus(Unit, R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS);
            LogDebug(("I2C%d: Bus recovery after timeout %s (ret=%d)\r\n", Unit, (recovery_ret == 0) ? "succeeded" : "failed", recovery_ret));
            return -1;
        }
    }

}

static int RCar_I2C_Init(i2c_instance_ctrl_t * p_instance_ctrl)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    int ret;

    if ((p_instance_ctrl->p_cfg->dma_single == true) && (p_instance_ctrl->p_cfg->dma_cont == true))
    {
        LogError(("ERROR: dma_single and dma_cont cannot be used together\n"));
        return -1;
    }

    ret = rcar_i2c_reset_unit(Unit);

    if (ret != 0U)
    {
        return ret;
    }

    if ((uint32_t)Unit >= R_I2C_LAST)
    {
        LogError(("[%s] Wrong I2C Unit %d\r\n", __func__, Unit));
        return -1;
    }

    uint32_t clock_id = i2c_clock_domain_id[Unit];

    ret = R_StateManager_ClockOn(clock_id);
    if (ret != 0U)
    {
        return ret;
    }

    if (rcar_i2c_clock_rate_set(p_instance_ctrl) != 0)
    {
        return -1;
    }

    if ((p_instance_ctrl->p_cfg->dma_single == true) || (p_instance_ctrl->p_cfg->dma_cont == true))
    {
        ret = RCAR_DMAC_CTRL_INIT(p_instance_ctrl->p_cfg->dmac_unit, DRV_RTDMAC_PRIO_FIX);
        if (ret != 0) 
        {
            return -1;
        }

        i2c_dma_irq_t *p_dma_irq = (i2c_dma_irq_t *)pvPortMalloc(sizeof(i2c_dma_irq_t));
        if (p_dma_irq == NULL)
        {
            LogError(("ERROR: Malloc failed for I2C DMAC IRQ\n"));
            return -1;
        }
        (void)memset(p_dma_irq, 0, sizeof(i2c_dma_irq_t));
        p_instance_ctrl->p_dmac_handle_irq = &p_dma_irq->dmac_irq_cfg;

        p_instance_ctrl->p_dmac_handle_irq->p_dma_cfg = (rDmacCfg_t *)pvPortMalloc(sizeof(rDmacCfg_t));
        if (p_instance_ctrl->p_dmac_handle_irq->p_dma_cfg == NULL)
        {
            LogError(("ERROR: Malloc failed for I2C DMAC config\n"));
            rcar_i2c_dma_free(p_instance_ctrl);
            return -1;
        }
        (void)memset(p_instance_ctrl->p_dmac_handle_irq->p_dma_cfg, 0, sizeof(rDmacCfg_t));

        p_instance_ctrl->p_dmac_handle_irq->Unit = p_instance_ctrl->p_cfg->dmac_unit;
        p_instance_ctrl->p_dmac_handle_irq->SubCh = p_instance_ctrl->p_cfg->dmac_channel;
        p_instance_ctrl->p_dmac_handle_irq->irq_channel = p_instance_ctrl->p_cfg->dmac_irq_id;
        p_instance_ctrl->p_dmac_handle_irq->p_context = p_instance_ctrl;    /* I2C instance returned to DMA callback */

        p_dma_irq->dmac_irq_context.ctx = p_instance_ctrl->p_dmac_handle_irq; /* DMA config returned to the DMAC IRQ handler */

        /* rcar_i2c_dma_callback clears ICDMAER, which is too early in continuous mode */
        void (*dma_cb)(void *) = (p_instance_ctrl->p_cfg->dma_cont == true) ? rcar_i2c_dma_continuous_callback : rcar_i2c_dma_callback;

        ret = RCAR_DMAC_CALLBACK_SET(p_instance_ctrl->p_dmac_handle_irq, dma_cb, &p_dma_irq->dmac_irq_context);
        if (ret != 0) 
        {
            rcar_i2c_dma_free(p_instance_ctrl);
            return -1;
        }

        ret = RCar_I2C_InterruptSetUp(p_instance_ctrl->p_cfg->channel, rcar_i2c_isr, p_instance_ctrl);
        if (ret != 0)
        {
            rcar_i2c_dma_free(p_instance_ctrl);
            return -1;
        }

    }
    return 0;
}

static int32_t loc_ReadCommon(r_i2c_Unit_t Unit, uint32_t SlaveAddr,
                               uint8_t *Bytes, uint32_t NumBytes, uint64_t event_timeout_counts)
{
    (void)SlaveAddr;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint32_t val;
    uint32_t i;
    int r;

    /* Wait for the slave address to be transmitted*/
    r = loc_WaitMsrEvent(Unit, R_I2C_MAT_BIT, event_timeout_counts);
    if (r < 0) {
        LogError(("[loc_ReadCommon] loc_WaitMsrEvent : Return value(r) is %d.(Wait for the slave address to be transmitted) Failed(0)\r\n",r));
        return -1;
    }

    if (NumBytes == (uint32_t)1) {
        /* If there is only 1 byte to receive, generate a STOP
         * condition after the byte has been received */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x8A);

        /* Clear ICMSR_MAT and ICMSR_MDR bits to resume transfer of data */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
        val &= (uint32_t)~(R_I2C_MAT_BIT | R_I2C_MDR_BIT);
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Wait for transfer to complete */
        r = loc_WaitMsrEvent(Unit, (uint32_t)R_I2C_MDR_BIT, event_timeout_counts);
        if (r < 0) {
            LogError(("[loc_ReadCommon] loc_WaitMsrEvent : Return value(r) is %d.(Wait for transfer to complete) Failed(0)\r\n",r));
            return -1;
        }

        /* Copy the byte into the buffer */
        Bytes[0] = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICRXD);
        
        /* Clear MDR */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
        val &= ~(uint32_t)R_I2C_MDR_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Wait MST */
        r = loc_WaitMsrEvent(Unit, R_I2C_MST_BIT, event_timeout_counts);
        if (r < 0) 
        {
            return -1;
        }

        /* Clear MST */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
        val &= ~(uint32_t)R_I2C_MST_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        return 0;
    } else {

        /* Suspend data transfer */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x88);

        /* Clear ICMSR_MAT and ICMSR_MDR bits to resume transmission
         * of data */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
        val &= (uint32_t)~(R_I2C_MAT_BIT | R_I2C_MDR_BIT);

        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Wait for Data Empty event */
        r = loc_WaitMsrEvent(Unit, R_I2C_MDR_BIT, event_timeout_counts);
        if (r < 0) {
            LogError(("[loc_ReadCommon] loc_WaitMsrEvent : Return value(r) is %d.(Wait for Data Empty event 1) Failed(0)\r\n",r));
            return -1;
        }

        /* Copy the first byte into the buffer */
        Bytes[0] = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICRXD);

        i = 1;
        while (i < (NumBytes - (uint32_t)1)) {
            /* Clear ICMSR_MDR bit */
            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
            val &= (uint32_t)~R_I2C_MDR_BIT;
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

            /* Wait for Data Empty event */
            r = loc_WaitMsrEvent(Unit, R_I2C_MDR_BIT, event_timeout_counts);
            if (r < 0) {
                LogError(("[loc_ReadCommon] loc_WaitMsrEvent : Return value(r) is %d.(Wait for Data Empty event 2) Failed(%u)\r\n",r,i));
                return -1;
            }

            /* Copy the next byte into the buffer */
            Bytes[i++] = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICRXD);
        }

        /* Generate a STOP condition after transmission */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x8A);

        /* Clear ICMSR_MDR bit */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
        val &= (uint32_t)~R_I2C_MDR_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Wait for transmission to complete */
        r = loc_WaitMsrEvent(Unit, R_I2C_MDR_BIT, event_timeout_counts);
        if (r < 0) {
            LogError(("[loc_ReadCommon] loc_WaitMsrEvent : Return value(r) is %d.(Wait for transmission to complete) Failed(%u)\r\n",r,i));
            return -1;
        }

        /* Copy the last byte into the buffer */
        Bytes[i++] = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICRXD);

        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
        val &= ~(uint32_t)R_I2C_MDR_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Wait for transmission to complete */
        r = loc_WaitMsrEvent(Unit, R_I2C_MST_BIT, event_timeout_counts);
        if (r < 0) {
            return -1;
        }

        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
        val &= ~(uint32_t)R_I2C_MST_BIT; 
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        return 0;
    }
}

/*
 * Note: the slave address is 7 bits long, i.e. does not include the
 * direction bit.
 */
static int32_t RCar_I2C_Write(i2c_instance_ctrl_t * p_instance_ctrl, uint8_t * Bytes,
                     uint32_t NumBytes)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uint32_t SlaveAddr = p_instance_ctrl->p_cfg->slave;
    p_instance_ctrl->p_buff = Bytes;
    p_instance_ctrl->total = NumBytes;
    p_instance_ctrl->err   = false;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint32_t val;
    int r;
    uint64_t start;

    if (NumBytes == 0U)
    {
        LogError(("ERROR (%s): Invalid bytes number\n", __func__));
        return -1;
    }

    /* Clear Master Status register */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0);

    /* Reset Master Interrupt Enable register. No need to enable interrupt when using PIO polling mode */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);

    /* Set Master Address register (slave addr and write mode) */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR, ((SlaveAddr << 1) & ICMAR_MASK_WRITE));

    /* Load the first byte into the shift register */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICTXD, Bytes[0]);

    start = R_UTILS_GetTimerCounter();
    for (;;)
    {
        uint64_t now = R_UTILS_GetTimerCounter();

        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR);
        if ((val & R_I2C_FSDA_BIT) == 0U)
        {
            break;
        }
        if ((now - start) >= R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS)
        {
            return -1;
        }
    }

    if (rcar_i2c_use_dma(p_instance_ctrl, NumBytes, I2C_DMA_MIN_WRITE_BYTES))
    {
        /* Reset to the initial value so a failed transfer does not affect the next transfer */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);

        if (rcar_i2c_dma_setup_transfer(p_instance_ctrl) != 0)
        {
            LogError(("ERROR: DMA write transfer setup failed\n"));
            return -1;
        }
        /* 1st byte is loaded to ICTXD register for sending to bus at next step */
        p_instance_ctrl->loaded = DMA_BUFFER_START_OFFSET;

        /* Set Master Interrupt Enable register (MDEE=1, MATE=1, MNRE=1)*/
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDE_BIT | R_I2C_MAT_BIT | R_I2C_MNR_BIT);
        /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);
        return 0;
    }

    else
    {
        /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);

        /* Wait for the slave address to be transmitted*/
        r = loc_WaitMsrEvent(Unit, R_I2C_MAT_BIT, p_instance_ctrl->event_timeout_counts);
        if (r < 0) {
            LogError(("[R_I2C_Write] loc_WaitMsrEvent : Return value(r) is %d.(Wait for the slave address to be transmitted) Failed(0)\r\n",r));
            return -1;
        }

        if (NumBytes == 1) {
            /* If there is only 1 byte to transmit, generate a STOP
            * condition after transmission */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x8A);

            /* Clear ICMSR_MAT and ICMSR_MDE bits to resume transmission
            * of data */
            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
            val &= ~(R_I2C_MAT_BIT | R_I2C_MDE_BIT);
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

            /* Wait for transmission to complete */
            r = loc_WaitMsrEvent(Unit, R_I2C_MST_BIT, p_instance_ctrl->event_timeout_counts);
            if (r < 0) {
                LogError(("[R_I2C_Write] loc_WaitMsrEvent :Return value(r) is %d.(Wait for transmission to complete) Failed(0)\r\n",r));
                return -1;
            } else {
                val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
                val &= ~(uint32_t)R_I2C_MST_BIT;
                R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);
                return 0;
            }
        } else {
            int i;

            /* Clear ESG bit in ICMCR reg */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x88);

            /* Clear ICMSR_MAT and ICMSR_MDE bits to resume transmission
            * of data */
            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
            val &= ~(R_I2C_MAT_BIT | R_I2C_MDE_BIT);
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

            /* Wait for Data Empty event */
            r = loc_WaitMsrEvent(Unit, R_I2C_MDE_BIT, p_instance_ctrl->event_timeout_counts);
            if (r < 0) {
                LogError(("[R_I2C_Write] loc_WaitMsrEvent : Return value(r) is %d.(Wait for Data Empty event 1) Failed(0)\r\n",r));
                return -1;
            }

            i = 1;
            while (i < NumBytes) {
                /* Load the next byte into the shift register */
                R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICTXD, Bytes[i++]);

                /* Clear ICMSR_MDE bit */
                val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
                val &= ~R_I2C_MDE_BIT;
                R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

                /* Wait for Data Empty event */
                r = loc_WaitMsrEvent(Unit, R_I2C_MDE_BIT, p_instance_ctrl->event_timeout_counts);
                if (r < 0) {
                    LogError(("[R_I2C_Write] loc_WaitMsrEvent : Return value(r) is %d.(Wait for Data Empty event 2) Failed(%u)\r\n",r,--i));
                    return -1;
                }
            }

            /* Generate a STOP condition after transmission */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x8A);

            /* Clear ICMSR_MDE bit */
            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
            val &= ~R_I2C_MDE_BIT;
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

            /* Wait for transmission to complete */
            r = loc_WaitMsrEvent(Unit, R_I2C_MST_BIT, p_instance_ctrl->event_timeout_counts);
            if (r < 0) {
                LogError(("[R_I2C_Write] loc_WaitMsrEvent : Return value(r) is %d.(Wait for transmission to complete) Failed(%u)\r\n",r,--i));
                return -1;
            } else {
                val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
                val &= ~(uint32_t)R_I2C_MST_BIT;
                R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);
                return 0;
            }
        }
    }
}

// Read from slave at specified register offset
static int32_t RCar_I2C_ReadRegMap(i2c_instance_ctrl_t * p_instance_ctrl, uint32_t SlaveReg,
                          uint8_t *Bytes, uint32_t NumBytes)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uint32_t SlaveAddr = p_instance_ctrl->p_cfg->slave;
    p_instance_ctrl->p_buff = Bytes;
    p_instance_ctrl->total = NumBytes;
    p_instance_ctrl->err   = false;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint32_t val;
    int r;
    uint64_t start;

    if (NumBytes == 0U)
    {
        LogError(("ERROR (%s): Invalid bytes number\n", __func__));
        return -1;
    }

    /* Clear Master Status register */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0);

    /* Reset Master Interrupt Enable register. No need to enable interrupt when using PIO polling mode */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);

    /* Set Master Address register (slave addr + 0x00 write mode) */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR, (SlaveAddr << 1) & ICMAR_MASK_WRITE);

    /* Load the slave register address into the shift register */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICTXD, SlaveReg);

    start = R_UTILS_GetTimerCounter();
    for (;;)
    {
        uint64_t now = R_UTILS_GetTimerCounter();

        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR);
        if ((val & R_I2C_FSDA_BIT) == 0U)
        {
            break;
        }
        if ((now - start) >= R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS)
        {
            return -1;
        }
    }
    
    if (rcar_i2c_use_dma(p_instance_ctrl, NumBytes, I2C_DMA_MIN_READ_BYTES))
    {
        /* Reset to the initial value so a failed transfer does not affect the next transfer */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);

        if (rcar_i2c_dma_setup_transfer(p_instance_ctrl) != 0)
        {
            LogError(("ERROR: DMA read transfer setup failed\n"));
            return -1;
        }
        /* Set Master Interrupt Enable register (MDEE=1, MDRE=1, MATE=1, MNRE=1)*/
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDE_BIT | R_I2C_MDR_BIT | R_I2C_MAT_BIT | R_I2C_MNR_BIT);
        
        /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);
        return 0;
    }

    else
    {
        /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);
        
        /* Wait for the slave address to be transmitted */
        r = loc_WaitMsrEvent(Unit, R_I2C_MAT_BIT, p_instance_ctrl->event_timeout_counts);
        if (r < 0) {
            LogError(("[R_I2C_ReadRegMap] loc_WaitMsrEvent : Return value(r) is %d.(Wait for the slave address to be transmitted) Failed(0)\r\n",r));
            return -1;
        }
        /* Clear ESG bit in ICMCR reg */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, (uint32_t)0x88);

        /* Resume transmission (slave reg address) */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
        val &= (uint32_t)~(R_I2C_MAT_BIT | R_I2C_MDE_BIT);
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);
        /* Wait for the slave register address to be transmitted */
        r = loc_WaitMsrEvent(Unit, R_I2C_MDE_BIT, p_instance_ctrl->event_timeout_counts);
        if (r < 0) {
            LogError(("[R_I2C_ReadRegMap] loc_WaitMsrEvent : Return value(r) is %d.(Wait for the slave register address to be transmitted) Failed(0)\r\n",r));
            return -1;
        }
        /* Change from Write mode to Read mode */
        /* Set Master Address register (slave addr + 0x01 read mode) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR, ((SlaveAddr << 1) | (uint32_t)0x01) & ICMAR_MASK_READ);

        /* Set again the ESG bit in ICMCR, because we want a repeated
        * START condition on the bus when the data tranfer is resumed */
        /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, (uint32_t)0x89);

        /* Clear ICMSR_MDE bits to resume transmission of data */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
        val &= (uint32_t)~R_I2C_MDE_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        return loc_ReadCommon(Unit, SlaveAddr, Bytes, NumBytes, p_instance_ctrl->event_timeout_counts);
    }
}

// Read from slave at default offset 0x00
static int32_t RCar_I2C_Read(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t SlaveAddr, uint8_t *Bytes, uint32_t NumBytes, uint64_t event_timeout_counts)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint32_t val;
    uint64_t start;

    if (NumBytes == 0U)
    {
        LogError(("ERROR (%s): Invalid bytes number\n", __func__));
        return -1;
    }

    p_instance_ctrl->p_buff = Bytes;
    p_instance_ctrl->total = NumBytes;
    p_instance_ctrl->err   = false;

    /* Clear Master Status register */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0);

    /* Reset Master Interrupt Enable register. No need to enable interrupt when using PIO polling mode */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);

    /* Set Master Address register (slave addr + 0x01 read mode) */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR, ((SlaveAddr << 1) + 1) & ICMAR_MASK_READ);

    start = R_UTILS_GetTimerCounter();
    for (;;)
    {
        uint64_t now = R_UTILS_GetTimerCounter();

        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR);
        if ((val & R_I2C_FSDA_BIT) == 0U)
        {
            break;
        }
        if ((now - start) >= R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS)
        {
            return -1;
        }
    }

    if (rcar_i2c_use_dma(p_instance_ctrl, NumBytes, I2C_DMA_MIN_READ_BYTES))
    {
        /* Reset to the initial value so a failed transfer does not affect the next transfer */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);

        if (rcar_i2c_dma_setup_transfer(p_instance_ctrl) != 0)
        {
            LogError(("ERROR: DMA read transfer setup failed\n"));
            return -1;
        }

        /* Set Master Interrupt Enable register (MDRE=1, MATE=1, MNRE=1)*/
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MDR_BIT | R_I2C_MAT_BIT | R_I2C_MNR_BIT);

        /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);
        return 0;
    }
    
    /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);

    return loc_ReadCommon(Unit, SlaveAddr, Bytes, NumBytes, event_timeout_counts);
}

static int RCar_I2C_Close(i2c_instance_ctrl_t *p_instance_ctrl)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uint32_t clock_id = i2c_clock_domain_id[Unit];
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    int ret = 0;

    if ((p_instance_ctrl->p_cfg->dma_single == true) || (p_instance_ctrl->p_cfg->dma_cont == true))
    {
        if (rcar_i2c_irq_disable(Unit) != 0)
        {
            LogError(("Error: Disable I2C interrupt failed.\r\n"));
            ret = -1;
        }

        if (rcar_i2c_dma_deinit(p_instance_ctrl) != 0)
        {
            LogError(("Error: Deinit DMA failed.\r\n"));
            ret = -1;
        }
    }

    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, ICMCR_CLEAR);

    if (R_StateManager_ClockOff(clock_id) != 0)
    {
        LogError(("Error: Failed to set clock id %d OFF.\r\n", clock_id));
        ret = -1;
    }

    return ret;
}

static void rcar_i2c_dma_callback(void *p_context)
{
    if (!p_context) {
        LogError(("Error: Invalid context callback DMA\n"));
        return;
    }
     
    i2c_instance_ctrl_t *p_instance_ctrl = (i2c_instance_ctrl_t *)p_context;
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;

    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);

    if (p_instance_ctrl->read == false)
    {
        p_instance_ctrl->loaded = p_instance_ctrl->total;
    }

    /* Disable DMA transmission */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0); 
    return;
}

static int32_t rcar_dma_request_id(r_i2c_Unit_t Unit, bool is_read)
{
    /* Currently, not support channel 0 */ 
    uint32_t rx_ids[] = 
    {
        R_I2C_IF0, MID_RID_I2C1_MST_RX, MID_RID_I2C2_MST_RX,
        MID_RID_I2C3_MST_RX, MID_RID_I2C4_MST_RX, MID_RID_I2C5_MST_RX,
        MID_RID_I2C6_MST_RX, MID_RID_I2C7_MST_RX, MID_RID_I2C8_MST_RX
    }; 

    /* Currently, not support channel 0 */ 
    uint32_t tx_ids[] = 
    {
        R_I2C_IF0, MID_RID_I2C1_MST_TX, MID_RID_I2C2_MST_TX,
        MID_RID_I2C3_MST_TX, MID_RID_I2C4_MST_TX, MID_RID_I2C5_MST_TX,
        MID_RID_I2C6_MST_TX, MID_RID_I2C7_MST_TX, MID_RID_I2C8_MST_TX
    }; 
    
    if (Unit >= R_I2C_IF1 && Unit < R_I2C_LAST)
    {
        return is_read ? rx_ids[Unit] : tx_ids[Unit];
    }
    
    LogError(("ERROR: I2C channel %d does not support DMA currently\n", Unit));
    return -1;
}

static int rcar_i2c_dma_setup_transfer(i2c_instance_ctrl_t * p_instance_ctrl)
{
    volatile bool is_read = p_instance_ctrl->read;
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint8_t *buf;
    uint32_t len;

    if (is_read) 
    {
        if (p_instance_ctrl->total < I2C_DMA_MIN_READ_BYTES)
        {
            LogError(("ERROR: Data length is too small to use DMA I2C.\n"));
            return -1;
        }
        /* Read mode
         * The last two bytes needs to be fetched using PIO in
         * order for the STOP phase to work.
         */
        buf = p_instance_ctrl->p_buff;
        len = p_instance_ctrl->total - 2;
    } 
    else 
    {
        /* Write mode
         * First byte in message was sent using PIO.
         */
        if (p_instance_ctrl->total < I2C_DMA_MIN_WRITE_BYTES)
        {
            LogError(("ERROR: Data length is too small to use DMA I2C.\n"));
            return -1;
        }

        buf = p_instance_ctrl->p_buff + 1;
        len = p_instance_ctrl->total - 1;
    }

    rDmacCfg_t *cfg = p_instance_ctrl->p_dmac_handle_irq->p_dma_cfg;
    cfg->mSrcAddr = ((is_read) ? (i2c_base_addr + R_I2C_ICRXD) : (uintptr_t)(buf));
    cfg->mDestAddr = (is_read) ? (uintptr_t)buf : (i2c_base_addr + R_I2C_ICTXD);
    cfg->mSrcAddrMode = (is_read) ? DRV_RTDMAC_ADDR_FIXED : DRV_RTDMAC_ADDR_INCREMENTED;
    cfg->mDestAddrMode = (is_read) ? DRV_RTDMAC_ADDR_INCREMENTED : DRV_RTDMAC_ADDR_FIXED;
    cfg->mTransferCount = len;
    cfg->mDMAMode = DRV_DMAC_DMA_NO_DESCRIPTOR;
    cfg->mTransferUnit = DRV_RTDMAC_TRANS_UNIT_1BYTE;
    cfg->mResource = DRV_RTDMAC_RESOUCE_MAX;
    cfg->mLowSpeed = DRV_RTDMAC_SPEED_NORMAL;
    cfg->mPrioLevel = 0;
    int32_t request_id_dma = rcar_dma_request_id(Unit, is_read);
    if (request_id_dma == -1) 
    {
        LogError(("ERROR: Failed to get DMA request ID for channel %d\n", Unit));
        return -1;
    }
    cfg->mSourceRequest = request_id_dma;
    return 0;
}

static void rcar_i2c_irq_recv(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t msr)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    volatile bool read_done = p_instance_ctrl->dma_read_done;
    volatile bool final_phase_read = p_instance_ctrl->dma_final_phase_read;

    if ((msr & R_I2C_MAT_BIT) == R_I2C_MAT_BIT && (msr & R_I2C_MDR_BIT) == R_I2C_MDR_BIT)
    {
        /* Clear ESG */
        uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR) & 0xff;
        val &= ~R_I2C_ESG_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, val);

        /* Enable DMA receive mode */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, R_I2C_RMDMAE); 

        /* Clear MAT and MDR */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
        val &= ~R_I2C_MAT_BIT;
        val &= ~R_I2C_MDR_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Enable DMAC for receive mode */
        RCAR_DMAC_EXEC(p_instance_ctrl->p_dmac_handle_irq->Unit, p_instance_ctrl->p_dmac_handle_irq->SubCh, p_instance_ctrl->p_dmac_handle_irq->p_dma_cfg, 0);
        return;
    }

    if (final_phase_read == false && read_done == false)
    {
        /* Make STOP condition */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x8A);
        
        /* Read ICRXD to get the next-to-last-byte and save it to buffer */
        p_instance_ctrl->p_buff[p_instance_ctrl->total - 2] = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICRXD) & (uint32_t)0xff;  

        /* Clear MDR */
        uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
        val &= ~R_I2C_MDR_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Next time interrupt will be the last byte for reading */
        p_instance_ctrl->dma_final_phase_read = true;
        return;
    }

    else if (final_phase_read == true && read_done == false)
    {
        /* Read ICRXD to get the last byte and save it to buffer */
        p_instance_ctrl->p_buff[p_instance_ctrl->total - 1] = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICRXD) & (uint32_t)0xff;
        
        /* Clear MDR */
        uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
        val &= ~R_I2C_MDR_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        /* Enable MST interrupt for getting ICMSR.MST = 1 event */
        val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMIER) & 0x7f;
        val |= R_I2C_MST_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, val);

        p_instance_ctrl->dma_read_done = true;
        return;
    }

    else /*read_done == true */
    {
        /* Disable all interrupt I2C */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0);
        
        /* Clear MST */
        uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
        val &= ~R_I2C_MST_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

        rcar_i2c_get_dma_irq_struct(p_instance_ctrl)->busy = false;

        if (p_instance_ctrl->p_callback != NULL) 
        {
            i2c_master_callback_args_t args = 
            {
                .event = I2C_MASTER_EVENT_RX_COMPLETE,
                .p_context = p_instance_ctrl->p_context /* User context passed to R_I2C_CallbackSet() */
            };
            p_instance_ctrl->p_callback(&args);
        }
        
        return;
    }
}

static void rcar_i2c_irq_send(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t msr)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    volatile bool read = p_instance_ctrl->read;
    volatile bool write_done = p_instance_ctrl->dma_write_done;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);

    /* Handle both Read & Write */
    if ((msr & R_I2C_MAT_BIT) == R_I2C_MAT_BIT) 
    {
        /* Clear ESG */
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x88);
        
        /* Clear MAT, MDE */
        uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
        val &= ~R_I2C_MAT_BIT;
        val &= ~R_I2C_MDE_BIT;
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);
        return; 
    }

    /* Read handle */
    if (read == true)
    {
        if ((msr & R_I2C_MDE_BIT) == R_I2C_MDE_BIT)
        {
            /* Change from Write mode to Read mode */
            /* Set Master Address register (slave addr + 0x01 read mode) */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMAR, ((p_instance_ctrl->p_cfg->slave << 1) | 0x01) & ICMAR_MASK_READ);

            /* Set again the ESG bit in ICMCR, because we want a repeated
            * START condition on the bus when the data tranfer is resumed */
            /* Set Master Control register (MDBS=1, MIE=1, ESG=1) */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x89);

            /* Clear ICMSR_MDE bits to resume transmission of data */
            uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
            val &= ~R_I2C_MDE_BIT;
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);
            return;
        }
    }

    /* Write handle */
    else
    {
        if (p_instance_ctrl->loaded == DMA_BUFFER_START_OFFSET)
        {
            /* Setting DMA */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, R_I2C_TMDMAE);
            RCAR_DMAC_EXEC(p_instance_ctrl->p_dmac_handle_irq->Unit, p_instance_ctrl->p_dmac_handle_irq->SubCh, p_instance_ctrl->p_dmac_handle_irq->p_dma_cfg, 0);
            return;
        }

        else if (p_instance_ctrl->loaded >= p_instance_ctrl->total && write_done == false) 
        {
            /* Clear MDE */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, (uint32_t)0x8A);
            uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
            val &= ~R_I2C_MDE_BIT;
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

            p_instance_ctrl->dma_write_done = true;
            /* Enable MST interrupt */
            val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMIER) & 0xff;
            val |= R_I2C_MST_BIT;
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, val);
            return;
        }

        else if (write_done == true)
        {
            /* Clear MST */
            uint32_t val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & 0x7f;
            val &= ~R_I2C_MST_BIT;
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, val);

            /* Disable all I2C interrupt */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0);
            
            rcar_i2c_get_dma_irq_struct(p_instance_ctrl)->busy = false;

            if (p_instance_ctrl->p_callback != NULL) 
            {
                i2c_master_callback_args_t args = 
                {
                    .event = I2C_MASTER_EVENT_TX_COMPLETE,
                    .p_context = p_instance_ctrl->p_context /* User context passed to R_I2C_CallbackSet() */
                };
                p_instance_ctrl->p_callback(&args);
            }
            
            return;
        }
        else
        {
            return;
        }
    }
}

static int RCar_I2C_InterruptSetUp(r_i2c_Unit_t Unit, IrqHandlerFn handler, void *ctx)
{
    uint32_t int_id;

    if ((uint32_t)Unit >= R_I2C_LAST)
    {
        LogError(("[%s] Wrong I2C Unit %d\r\n", __func__, Unit));
        return -1;
    }

    int_id = i2c_int_id[Unit];

    /* Set Handler for Irq */
    Irq_SetupEntry(int_id, handler, ctx);

    /* Set priority for Irq */
    Irq_SetPriority(int_id, IPRIORITY(3));

    /* Enable Irq */
    Irq_Enable(int_id);

    return 0;
}

static int rcar_i2c_irq_disable(r_i2c_Unit_t Unit)
{
    uint32_t int_id;

    if ((uint32_t)Unit >= R_I2C_LAST)
    {
        LogError(("[%s] Wrong I2C Unit %d\r\n", __func__, Unit));
        return -1;
    }

    int_id = i2c_int_id[Unit];

    /* Disable Irq */
    Irq_Disable(int_id);

    return 0;
}

static int rcar_i2c_irq_handler(i2c_instance_ctrl_t * p_instance_ctrl)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint32_t msr;
    uint32_t val;

    /* Only handle interrupts that are currently enabled */
    msr = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & (uint32_t)0x7f;
    msr &= R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMIER);

    /* There are no event to handle */
    if (msr == 0U)
    {
        return 0;
    }

    if (p_instance_ctrl->p_cfg->dma_cont == true)
    {
        rcar_i2c_continuous_irq(p_instance_ctrl, msr);
        return 0;
    }

    if ((msr & R_I2C_MAL_BIT) != 0) {
        /* Arbitration lost */
        LogDebug(("ERROR: I2C arbitration lost\n"));
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0);
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0);
    }

    if ((msr & R_I2C_MNR_BIT) != 0) {
        /* HW automatically sends STOP after received NACK */
        LogDebug(("ERROR: I2C NACK received - auto STOP\n"));
        p_instance_ctrl->err = true;

        if (p_instance_ctrl->p_cfg->dma_single == true)
        {
            /* After NACK, no more DMA requests come from I2C, so DMA channel
             * stays busy and the next RCAR_DMAC_EXEC would fail with CH_BUSY.
             * Stop it here so the next transfer can start. */
            RCAR_DMAC_STOP(p_instance_ctrl->p_dmac_handle_irq->Unit,
                        p_instance_ctrl->p_dmac_handle_irq->SubCh);
        }

        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MST_BIT);
        return 0;
    }

    if (p_instance_ctrl->err == true)   /* only MST is enabled here */
    {
        if ((msr & R_I2C_MST_BIT) != 0U)
        {
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0U);

            rcar_i2c_get_dma_irq_struct(p_instance_ctrl)->busy = false;

            /* call the user callback with I2C_MASTER_EVENT_ABORTED */
            if (p_instance_ctrl->p_callback != NULL) 
            {
                i2c_master_callback_args_t args = 
                {
                    .event = I2C_MASTER_EVENT_ABORTED,
                    .p_context = p_instance_ctrl->p_context /* User context passed to R_I2C_CallbackSet() */
                };
                p_instance_ctrl->p_callback(&args);
            } 
        }
        
        return 0;
    }
    
    val = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMAR) & (uint32_t)0x1;

    if (val != 0) {
        rcar_i2c_irq_recv(p_instance_ctrl, msr);
    } else {
        rcar_i2c_irq_send(p_instance_ctrl, msr);
    }

    return 0;
}

/* Abort the running DMA transfer and leave the instance idle, as after R_I2C_Open(). */
static int i2c_abort_seq_master (i2c_instance_ctrl_t * const p_instance_ctrl) 
{    
    r_i2c_Unit_t Unit;
    uintptr_t i2c_base_addr;
    rDmacIrqCfg_t *p_irq_dma;
    int ret = 0;

    if ((p_instance_ctrl == NULL) || (p_instance_ctrl->p_cfg == NULL))
    {
        return 0;
    }
    if ((p_instance_ctrl->p_cfg->dma_single != true) && (p_instance_ctrl->p_cfg->dma_cont != true))
    {
        return 0;   /* PIO transfers are blocking, so there is nothing to abort */
    }
    p_irq_dma = p_instance_ctrl->p_dmac_handle_irq;
    if (p_irq_dma == NULL)
    {
        return 0;
    }

    Unit = p_instance_ctrl->p_cfg->channel;
    i2c_base_addr = rcar_i2c_get_reg_base(Unit);

    /* No interrupt may finish or restart the transfer meanwhile */
    if (rcar_i2c_irq_disable(Unit) != 0)
    {
        ret = -1;
    }

    /* No more DMA requests from the I2C, then stop the DMAC (clears DE, so the next EXEC is not CH_BUSY) */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);
    if (RCAR_DMAC_STOP(p_irq_dma->Unit, p_irq_dma->SubCh) != 0U)
    {
        LogError(("I2C%d: abort, DMAC stop failed\r\n", Unit));
        ret = -1;
    }

    if (recover_bus(Unit, R_I2C_RECOVER_TIMEOUT_COUNT_FOR_500MS) != 0)
    {
        ret = -1;   /* a slave may still hold SDA low */
    }

    /* Reset the I2C module and set it up again */
    if (rcar_i2c_reset_unit(Unit) != 0)
    {
        ret = -1;
    }

    if (rcar_i2c_clock_rate_set(p_instance_ctrl) != 0)
    {
        ret = -1;
    }

    /* Back to idle */
    p_instance_ctrl->err = false;
    p_instance_ctrl->loaded = 0U;
    p_instance_ctrl->total = 0U;
    p_instance_ctrl->dma_write_done = false;
    p_instance_ctrl->dma_read_done = false;
    p_instance_ctrl->dma_final_phase_read = false;
    rcar_i2c_get_dma_irq_struct(p_instance_ctrl)->busy = false;

    if (RCar_I2C_InterruptSetUp(Unit, rcar_i2c_isr, p_instance_ctrl) != 0)
    {
        ret = -1;
    }
    return ret;
}

static void rcar_i2c_isr(void * const p_context)
{
    i2c_instance_ctrl_t * p_instance_ctrl = (i2c_instance_ctrl_t *) p_context;

    // Call to HAL driver to process data.
    (void)rcar_i2c_irq_handler(p_instance_ctrl);

    // if (p_instance_ctrl->p_callback != NULL) {
    //     p_instance_ctrl->p_callback(p_context);
    // }
}

static int32_t rcar_i2c_reset_unit(r_i2c_Unit_t Unit)
{
    int ret;

    if ((uint32_t)Unit >= R_I2C_LAST)
    {
        LogError(("[%s] Wrong I2C Unit %d\r\n", __func__, Unit));
        return -1;
    }

    uint32_t reset_id = i2c_reset_domain_id[Unit];

    ret = R_StateManager_Reset(reset_id);
    if (ret != 0)
    {
        return ret;
    }

    return 0;
}

static uintptr_t rcar_i2c_get_reg_base(r_i2c_Unit_t I2cUnit)
{
    if ((uint32_t)I2cUnit >= (sizeof(i2c_base) / sizeof(i2c_base[0])))
    {
        LogError(("I2C channel %d not exist!\n", I2cUnit));
        return I2C_INVALID_ADDR;
    }

    return i2c_base[I2cUnit];
}

/* Attempt bus recovery by requesting STOP and waiting for bus free. */
static int recover_bus(r_i2c_Unit_t Unit, uint64_t recovery_count)
{
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(Unit);
    uint32_t mcr;
    uint64_t start;

    /* Prevent interrupt handler from consuming the status. */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);

    /* Clear all status */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0);

    /* Request STOP: MDBS=1, MIE=1, FSB=1, ESG=0. */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, 0x8AU);

    start = R_UTILS_GetTimerCounter();

    for (;;)
    {
        uint64_t now = R_UTILS_GetTimerCounter();

        mcr = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMCR);

        if ((mcr & R_I2C_FSDA_BIT) == 0U)
        {
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMCR, ICMCR_CLEAR);
            return 0;
        }

        if ((now - start) >= recovery_count)
        {
            uint32_t msr = R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICMSR) & ICMSR_MASK;
            LogError(("I2C%d: STOP recovery timed out. Recovery bus failed, bus may still busy: ICMCR=0x%08x ICMSR=0x%08x\r\n", Unit, mcr, msr));
            return -1;
        }
    }
}

static void rcar_i2c_dma_free(i2c_instance_ctrl_t * p_instance_ctrl)
{
    rDmacIrqCfg_t *p_irq_dma = p_instance_ctrl->p_dmac_handle_irq;
    i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);   /* dmac_irq_cfg is the first member */

    if (p_irq_dma == NULL)
    {
        return;
    }

    if (p_dma->p_desc_raw != NULL)
    {
        vPortFree(p_dma->p_desc_raw);
    }
    if (p_irq_dma->p_dma_cfg != NULL)
    {
        vPortFree(p_irq_dma->p_dma_cfg);
    }
    vPortFree(p_irq_dma);
    p_instance_ctrl->p_dmac_handle_irq = NULL;
}

static int rcar_i2c_dma_deinit(i2c_instance_ctrl_t * p_instance_ctrl)
{
    int ret = 0;
    rDmacIrqCfg_t *p_irq_dma = p_instance_ctrl->p_dmac_handle_irq;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);

    if (p_irq_dma == NULL)
    {
        return 0;
    }

    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);  /* Stop I2C DMA requests */

    if (RCAR_DMAC_STOP(p_irq_dma->Unit, p_irq_dma->SubCh) != 0U) /* Stop DMA channel */
    {
        ret = -1;
    }

    Irq_Disable(p_irq_dma->irq_channel);

    rcar_i2c_dma_free(p_instance_ctrl);

   return ret;
}

/*  DMA is used only when the instance is in DMA mode and the length meets the DMA minimum. 
    I2C will fallback to use PIO instead of using DMA if the conditions not meet */
static bool rcar_i2c_use_dma(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t bytes, uint32_t min_bytes)
{
    if (p_instance_ctrl->p_cfg->dma_single == false)
    {
        return false;
    }

    if (bytes < min_bytes)
    {
        return false;
    }
    
    return true;
}

/* PIO polls ICMSR, so the DMA ISR must not run (and consume the status) meanwhile */
static void rcar_i2c_pio_irq_mask(i2c_instance_ctrl_t *p_instance_ctrl)
{
    if (p_instance_ctrl->p_cfg->dma_single == true)
    {
        (void)rcar_i2c_irq_disable(p_instance_ctrl->p_cfg->channel);
    }
}

/* Restore irq for DMA using if needed */
static int rcar_i2c_pio_irq_restore(i2c_instance_ctrl_t *p_instance_ctrl)
{
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;

    if (p_instance_ctrl->p_cfg->dma_single == true)
    {
        R_I2C_PRV_RegWrite32(rcar_i2c_get_reg_base(Unit) + R_I2C_ICMIER, 0U);
        return RCar_I2C_InterruptSetUp(Unit, rcar_i2c_isr, p_instance_ctrl);
    }
    return 0;
}

/* Keep-and-grow: reuse the table if it is big enough, otherwise replace it by a bigger one.
 * Called from R_I2C_WriteContinuous() only when no transfer is running, so the DMAC does not use the old table.
 * vPortFree must not be called from an interrupt: the table is freed here or in R_I2C_Close() */
static int rcar_i2c_continuous_desc_prepare(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t unit_count)
{
    i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);
    uintptr_t desc_addr;

    if (p_dma->desc_count >= unit_count)
    {
        return 0;
    }

    if (p_dma->p_desc_raw != NULL)
    {
        vPortFree(p_dma->p_desc_raw);
        p_dma->p_desc_raw = NULL;
        p_dma->p_desc = NULL;
        p_dma->desc_count = 0U;
    }

    /* One descriptor per unit. 16 extra bytes are the room lost when the address is rounded up */
    p_dma->p_desc_raw = pvPortMalloc((unit_count * sizeof(rDmacDescMemCfg_t)) + 16U);
    if (p_dma->p_desc_raw == NULL)
    {
        LogError(("ERROR: Malloc failed for I2C DMAC descriptors\n"));
        return -1;
    }
    desc_addr = I2C_ALIGN_UP_16(p_dma->p_desc_raw);
    p_dma->p_desc = (rDmacDescMemCfg_t *)desc_addr;
    p_dma->desc_count = unit_count;

    LogDebug(("I2C%d: descriptor table, malloc addr=0x%lx, aligned addr=0x%lx (+%lu bytes)\r\n",
              p_instance_ctrl->p_cfg->channel,
              (unsigned long)(uintptr_t)p_dma->p_desc_raw,
              (unsigned long)desc_addr,
              (unsigned long)(desc_addr - (uintptr_t)p_dma->p_desc_raw)));
    return 0;
}

/* One descriptor per unit.
 * TX: byte 0 of unit 0 is written to ICTXD by the CPU, so descriptor 0 starts at byte 1.
 * RX: the DMAC reads every byte (UM 140.3.10.11 step 9), byte 0 included */
static int rcar_i2c_continuous_setup_dma(i2c_instance_ctrl_t *p_instance_ctrl, uint8_t *p_buf, uint32_t unit_bytes,
                                   uint32_t unit_count, rDmacDescCfg_t *p_desc_cfg)
{
    volatile bool is_read = p_instance_ctrl->read;
    r_i2c_Unit_t Unit = p_instance_ctrl->p_cfg->channel;
    i2c_dma_irq_t *p_dma = rcar_i2c_get_dma_irq_struct(p_instance_ctrl);
    rDmacDescMemCfg_t *p_desc = p_dma->p_desc;
    rDmacCfg_t *cfg = p_dma->dmac_irq_cfg.p_dma_cfg;
    uintptr_t i2c_data = rcar_i2c_get_reg_base(Unit) + (is_read ? R_I2C_ICRXD : R_I2C_ICTXD);
    int32_t request_id = rcar_dma_request_id(Unit, is_read);

    if (request_id == -1)
    {
        return -1;
    }

    for (uint32_t i = 0U; i < unit_count; i++)
    {
        uint8_t *p_data;   /* first byte of this unit that the DMAC reads */
        uint32_t len;      /* number of bytes the DMAC transfers for this unit */

        p_data = p_buf + (i * unit_bytes);
        len    = unit_bytes;

        if (i == 0U && (is_read == false))
        {
            /* TX only: Byte 0 of unit 0 is sent by PIO, so the DMAC starts at byte 1 */
            p_data = p_data + 1U;
            len    = len - 1U;
        }

        p_desc[i].SAR  = is_read ? (uint32_t)i2c_data : (uint32_t)p_data;
        p_desc[i].DAR  = is_read ? (uint32_t)p_data : (uint32_t)i2c_data;
        p_desc[i].TCR  = len;
        p_desc[i].CHCR = 0U;   /* not used: mCHCRUpdate = false */
    }

    cfg->mSrcAddr       = p_desc[0].SAR;
    cfg->mDestAddr      = p_desc[0].DAR;
    cfg->mTransferCount = p_desc[0].TCR;
    cfg->mDMAMode       = DRV_DMAC_DMA_DESC_NORMAL;
    cfg->mSrcAddrMode   = is_read ? DRV_RTDMAC_ADDR_FIXED : DRV_RTDMAC_ADDR_INCREMENTED;
    cfg->mDestAddrMode  = is_read ? DRV_RTDMAC_ADDR_INCREMENTED : DRV_RTDMAC_ADDR_FIXED;
    cfg->mTransferUnit  = DRV_RTDMAC_TRANS_UNIT_1BYTE;
    cfg->mResource      = DRV_RTDMAC_RESOUCE_MAX;      /* request from peripheral */
    cfg->mLowSpeed      = DRV_RTDMAC_SPEED_NORMAL;
    cfg->mPrioLevel     = 0;
    cfg->mSourceRequest = request_id;

    (void)memset(p_desc_cfg, 0, sizeof(*p_desc_cfg));
    p_desc_cfg->mDescBaseAddr   = (uintptr_t)p_desc;
    p_desc_cfg->mDescCount      = (uint8_t)unit_count;
    p_desc_cfg->mDescIndex      = 0U;
    p_desc_cfg->mDescRead1st    = true;                  /* start from descriptor 0 */
    p_desc_cfg->mStateEndEnable = false;                 /* one interrupt at the end */
    p_desc_cfg->mDescUpdate.mSrcAddrUpdate    = true;
    p_desc_cfg->mDescUpdate.mDestAddrUpdate   = true;
    p_desc_cfg->mDescUpdate.mTransCountUpdate = true;
    p_desc_cfg->mDescUpdate.mCHCRUpdate       = false;
    return 0;
}

/* dmac_irq_cfg is the first member of i2c_dma_irq_t, so both have the same address */
static i2c_dma_irq_t *rcar_i2c_get_dma_irq_struct(i2c_instance_ctrl_t const *p_instance_ctrl)
{
    void *p_obj = p_instance_ctrl->p_dmac_handle_irq;

    return (i2c_dma_irq_t *)p_obj;
}

/* DMAC end, TX and RX.
 * TX: the last byte is in ICTXD, the I2C still has to send it.
 * RX: the last byte is in the buffer, the I2C still has to finish the transfer.
 * STOP of the last unit is still to come in both cases */
static void rcar_i2c_dma_continuous_callback(void *p_context)
{
    i2c_instance_ctrl_t *p_instance_ctrl = (i2c_instance_ctrl_t *)p_context;
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);

    /* Normally DMAC callback comes first. But if slave NACKs the last byte while this interrupt is still pending
     * (e.g. CPU in a critical section), both interrupts are pending and I2C irq may run first and call finish function.
     * Re-enabling MST/MNR then could give the user a second, wrong callback */
    if (rcar_i2c_get_dma_irq_struct(p_instance_ctrl)->busy == false)
    {
        return;   /* finished, aborted, or a late DMAC interrupt */
    }

    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, R_I2C_MST_BIT | R_I2C_MNR_BIT);      /* Slave can still NACK the last bytes, so should keep MNR interrupt */
}

/* I2C interrupt of a dma_cont instance */
static void rcar_i2c_continuous_irq(i2c_instance_ctrl_t *p_instance_ctrl, uint32_t msr)
{
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);

    /* MDE/MAT reach the CPU only when they are not DMA requests (e.g. after a NACK on the address, TMDMACE is cleared).
     * R_I2C_WriteContinuous() handles it by polling -> just mask them to prevent an unhandled interrupt re-enter forever. */
    if ((msr & (R_I2C_MNR_BIT | R_I2C_MST_BIT)) == 0U)
    {
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);
        return;
    }

    if ((msr & R_I2C_MNR_BIT) != 0U)
    {
        /* NACK: the HW sends STOP by itself. Stop the DMAC, otherwise the next
         * RCAR_DMAC_EXEC fails with CH_BUSY. */
        (void)RCAR_DMAC_STOP(p_instance_ctrl->p_dmac_handle_irq->Unit, p_instance_ctrl->p_dmac_handle_irq->SubCh);
        R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);

        rcar_i2c_continuous_finish(p_instance_ctrl, I2C_MASTER_EVENT_ABORTED);
        return;
    }

    if ((msr & R_I2C_MST_BIT) != 0U)
    {
        uint32_t dmace = (p_instance_ctrl->read == true) ? I2C_CONT_RMDMACE : I2C_CONT_TMDMACE;
        if ((R_I2C_PRV_RegRead32(i2c_base_addr + R_I2C_ICDMAER) & dmace) != 0U)
        {
            LogDebug(("TMDMACE should be cleared when the last STOP is done\n"));
            rcar_i2c_continuous_finish(p_instance_ctrl, I2C_MASTER_EVENT_ABORTED);
            return;
        }
        rcar_i2c_continuous_finish(p_instance_ctrl, (p_instance_ctrl->read == true) ? I2C_MASTER_EVENT_RX_COMPLETE : I2C_MASTER_EVENT_TX_COMPLETE);
    }
}

/* Transfer done or aborted: leave the I2C idle, then tell the user. Called from interrupts only */
static void rcar_i2c_continuous_finish(i2c_instance_ctrl_t *p_instance_ctrl, i2c_master_event_t event)
{
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);

    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMIER, 0U);
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICDMAER, 0U);   /* TMDMAE is not cleared by HW */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMSR, 0U);
    p_instance_ctrl->total = 0U;
    rcar_i2c_get_dma_irq_struct(p_instance_ctrl)->busy = false;

    if (p_instance_ctrl->p_callback != NULL)
    {
        i2c_master_callback_args_t args =
        {
            .event     = event,
            .p_context = p_instance_ctrl->p_context
        };
        p_instance_ctrl->p_callback(&args);
    }
}

static int rcar_i2c_clock_rate_set(i2c_instance_ctrl_t *p_instance_ctrl)
{
    uintptr_t i2c_base_addr = rcar_i2c_get_reg_base(p_instance_ctrl->p_cfg->channel);
    
    uint32_t I2C_ClockRate = p_instance_ctrl->p_cfg->rate;
    switch (I2C_ClockRate)
    {
        /* 100KHz and 400KHz use normal mode */
        case I2C_MASTER_RATE_STANDARD:
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICCCR2, R_I2C_ICCCR2_INITIAL_VAL);
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICCCR, R_I2C_ICCCR_100KHz);
            break;
        case I2C_MASTER_RATE_FAST:
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICCCR2, R_I2C_ICCCR2_INITIAL_VAL);
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICCCR, R_I2C_ICCCR_400KHz);
            break;
        /* 1MHz use Duty variable mode */    
        case I2C_MASTER_RATE_FASTPLUS:
            /* Set SCL Mask Control regiters (Variable Duty ratio only) */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICMPR, 0x13);

            /* Set SCL High Control regiters (Variable Duty ratio only) */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICHPR, 0x15);

            /* Set SCL Low Control regiters (Variable Duty ratio only) */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICLPR, 0x15);

            /* Set Clock Control register 2 */
            R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICCCR2, 0x87);
            break;
        default:
            LogError(("Invalid I2C ClockRate\n"));
            return -1;
    }

    /* Set First Bit Setup Cycle register (1st bit setup cycle = 17*Tcyc) */
    R_I2C_PRV_RegWrite32(i2c_base_addr + R_I2C_ICFBSCR, 0x0F);
    return 0;
}
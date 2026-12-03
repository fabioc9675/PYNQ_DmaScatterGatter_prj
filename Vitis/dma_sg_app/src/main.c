/*
 * AXI DMA Scatter-Gather - Stage 1: loopback with polling
 *
 * MM2S -> AXI4-Stream Data FIFO -> S2MM
 * Sends NUM_PKTS packets of PKT_BYTES (1 packet = 1 descriptor) and
 * checks that they come back unchanged.
 */

#include "xparameters.h"
#include "xaxidma.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xstatus.h"

#include "xscugic.h"
#include "xil_exception.h"
#include "xil_io.h"

/* ---------------------------------------------------------------------- */
/* Memory map (DDR: 0x0010_0000 .. 0x1FFF_FFFF, program at the start)      */
/* ---------------------------------------------------------------------- */
#define TX_BD_SPACE_BASE 0x10000000U /* TX descriptor ring          */
#define RX_BD_SPACE_BASE 0x10010000U /* RX descriptor ring          */
#define BD_SPACE_SIZE 0x00010000U    /* 64 KB per ring              */
#define TX_BUFFER_BASE 0x11000000U   /* data to send                */
#define RX_BUFFER_BASE 0x12000000U   /* received data               */

#define NUM_PKTS 8
#define PKT_BYTES 1024
#define PKT_WORDS (PKT_BYTES / 4)
#define TOTAL_BYTES (NUM_PKTS * PKT_BYTES)

/* Stage 3: buffers are NOT contiguous: one segment every 64 KB */
#define BUF_STRIDE 0x00010000U

#define POLL_TIMEOUT 10000000U

static XAxiDma AxiDma;

static int setup_rx(XAxiDma *dma);
static int setup_tx_and_send(XAxiDma *dma);
static int check_data(void);

/* ---------------------------------------------------------------------- */
/* Stage 2: interrupts                                                    */
/* ---------------------------------------------------------------------- */
#define INTC_DEVICE_ID XPAR_SCUGIC_SINGLE_DEVICE_ID
#define TX_INTR_ID XPAR_FABRIC_AXIDMA_0_MM2S_INTROUT_VEC_ID /* 61 */
#define RX_INTR_ID XPAR_FABRIC_AXIDMA_0_S2MM_INTROUT_VEC_ID /* 62 */

/* Interrupt coalescing: one interrupt every COALESCE_COUNT completed
   descriptors (1..255). Try 1 and NUM_PKTS and compare the counters. */
#define COALESCE_COUNT 1

static XScuGic Intc;

/* Shared between the ISRs and main(): must be volatile */
static volatile int tx_done = 0;
static volatile int rx_done = 0;
static volatile int tx_irqs = 0;
static volatile int rx_irqs = 0;
static volatile int dma_error = 0;

static int setup_intr(XAxiDma *dma);
static void tx_isr(void *callback);
static void rx_isr(void *callback);
static void dump_rx_bds(void);

int main(void)
{
    XAxiDma_Config *cfg;
    u32 timeout = POLL_TIMEOUT;
    int status;

    xil_printf("\r\n=== AXI DMA SG: one packet over %d descriptors ===\r\n",
               NUM_PKTS);

    /* 1. Initialize the driver and make sure the core has SG enabled */
    cfg = XAxiDma_LookupConfig(XPAR_AXIDMA_0_DEVICE_ID);
    if (cfg == NULL)
    {
        xil_printf("ERROR: no config for DMA %d\r\n", XPAR_AXIDMA_0_DEVICE_ID);
        return XST_FAILURE;
    }
    status = XAxiDma_CfgInitialize(&AxiDma, cfg);
    if (status != XST_SUCCESS)
    {
        xil_printf("ERROR: CfgInitialize failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    if (!XAxiDma_HasSg(&AxiDma))
    {
        xil_printf("ERROR: DMA is not in Scatter-Gather mode\r\n");
        return XST_FAILURE;
    }

    /* 2. Interrupt controller BEFORE starting the DMA */
    status = setup_intr(&AxiDma);
    if (status != XST_SUCCESS)
    {
        xil_printf("ERROR: setup_intr failed\r\n");
        return XST_FAILURE;
    }

    /* 3. RX first, then TX (same as stage 1) */
    status = setup_rx(&AxiDma);
    if (status != XST_SUCCESS)
    {
        xil_printf("ERROR: setup_rx failed\r\n");
        return XST_FAILURE;
    }
    status = setup_tx_and_send(&AxiDma);
    if (status != XST_SUCCESS)
    {
        xil_printf("ERROR: setup_tx_and_send failed\r\n");
        return XST_FAILURE;
    }

    /* 4. The CPU is free now: the ISRs count the completed descriptors */
    while ((tx_done < NUM_PKTS || rx_done < NUM_PKTS) && !dma_error)
    {
        if (--timeout == 0)
        {
            xil_printf("TIMEOUT: TX %d/%d, RX %d/%d\r\n",
                       tx_done, NUM_PKTS, rx_done, NUM_PKTS);
            return XST_FAILURE;
        }
    }
    if (dma_error)
    {
        xil_printf("ERROR: the DMA reported an error\r\n");
        return XST_FAILURE;
    }

    xil_printf("TX: %d descriptors, %d interrupts\r\n", tx_done, tx_irqs);
    xil_printf("RX: %d descriptors, %d interrupts\r\n", rx_done, rx_irqs);
    xil_printf("RX: %d descriptors, %d interrupts\r\n", rx_done, rx_irqs);
    dump_rx_bds();

    /* 5. Compare received data with sent data */
    if (check_data() != XST_SUCCESS)
    {
        xil_printf("FAIL: data mismatch\r\n");
        return XST_FAILURE;
    }

    xil_printf("PASS: %d packets of %d bytes received correctly\r\n",
               NUM_PKTS, PKT_BYTES);
    return XST_SUCCESS;
}

/* ---------------------------------------------------------------------- */
/* RX (S2MM): one descriptor per receive buffer                           */
/* ---------------------------------------------------------------------- */
static int setup_rx(XAxiDma *dma)
{
    XAxiDma_BdRing *ring = XAxiDma_GetRxRing(dma);
    XAxiDma_Bd tpl;
    XAxiDma_Bd *bd_first;
    XAxiDma_Bd *bd;
    UINTPTR buf = RX_BUFFER_BASE;
    u32 *rx = (u32 *)RX_BUFFER_BASE;
    int n_bds;
    int status;
    int i;
    int w;

    /* Polling mode: no interrupts */
    XAxiDma_BdRingIntDisable(ring, XAXIDMA_IRQ_ALL_MASK);

    /* How many 64-byte-aligned descriptors fit in the BD space */
    n_bds = XAxiDma_BdRingCntCalc(XAXIDMA_BD_MINIMUM_ALIGNMENT, BD_SPACE_SIZE);

    /* Build the ring (linked list of descriptors) in DDR.
       Physical and virtual addresses are the same: no MMU remapping. */
    status = XAxiDma_BdRingCreate(ring, RX_BD_SPACE_BASE, RX_BD_SPACE_BASE,
                                  XAXIDMA_BD_MINIMUM_ALIGNMENT, n_bds);
    if (status != XST_SUCCESS)
    {
        xil_printf("RX BdRingCreate failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Start every descriptor from an all-zero template */
    XAxiDma_BdClear(&tpl);
    status = XAxiDma_BdRingClone(ring, &tpl);
    if (status != XST_SUCCESS)
    {
        xil_printf("RX BdRingClone failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Clear RX buffers and push them to DDR, so no dirty cache line
       is written back on top of the data the DMA will write later */
    for (i = 0; i < NUM_PKTS; i++)
    {
        rx = (u32 *)(RX_BUFFER_BASE + i * BUF_STRIDE);
        for (w = 0; w < PKT_WORDS; w++)
        {
            rx[w] = 0;
        }
        Xil_DCacheFlushRange((UINTPTR)rx, PKT_BYTES);
    }

    /* Reserve NUM_PKTS descriptors and point each one to its buffer */
    status = XAxiDma_BdRingAlloc(ring, NUM_PKTS, &bd_first);
    if (status != XST_SUCCESS)
    {
        xil_printf("RX BdRingAlloc failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    bd = bd_first;
    for (i = 0; i < NUM_PKTS; i++)
    {
        XAxiDma_BdSetBufAddr(bd, buf);
        status = XAxiDma_BdSetLength(bd, PKT_BYTES, ring->MaxTransferLen);
        if (status != XST_SUCCESS)
        {
            xil_printf("RX BdSetLength failed (%d)\r\n", status);
            return XST_FAILURE;
        }
        XAxiDma_BdSetCtrl(bd, 0); /* RX: SOF/EOF are set by the HW */
        XAxiDma_BdSetId(bd, buf); /* our own tag: the buffer address */

        buf += BUF_STRIDE;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    /* Hand the descriptors to the HW (flushes them from cache) ... */
    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS)
    {
        xil_printf("RX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS)
    {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);

    /* ... and start: writes CURDESC, DMACR.RS=1 and TAILDESC */
    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS)
    {
        xil_printf("RX BdRingStart failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    xil_printf("RX ring: %d descriptors available, %d armed\r\n", n_bds, NUM_PKTS);
    return XST_SUCCESS;
}

/* ---------------------------------------------------------------------- */
/* TX (MM2S): one descriptor per packet, each with SOF and EOF            */
/* ---------------------------------------------------------------------- */
static int setup_tx_and_send(XAxiDma *dma)
{
    XAxiDma_BdRing *ring = XAxiDma_GetTxRing(dma);
    XAxiDma_Bd tpl;
    XAxiDma_Bd *bd_first;
    XAxiDma_Bd *bd;
    UINTPTR buf = TX_BUFFER_BASE;
    u32 *tx = (u32 *)TX_BUFFER_BASE;
    int n_bds;
    int status;
    int p, w;

    XAxiDma_BdRingIntDisable(ring, XAXIDMA_IRQ_ALL_MASK);

    n_bds = XAxiDma_BdRingCntCalc(XAXIDMA_BD_MINIMUM_ALIGNMENT, BD_SPACE_SIZE);
    status = XAxiDma_BdRingCreate(ring, TX_BD_SPACE_BASE, TX_BD_SPACE_BASE,
                                  XAXIDMA_BD_MINIMUM_ALIGNMENT, n_bds);
    if (status != XST_SUCCESS)
    {
        xil_printf("TX BdRingCreate failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    XAxiDma_BdClear(&tpl);
    status = XAxiDma_BdRingClone(ring, &tpl);
    if (status != XST_SUCCESS)
    {
        xil_printf("TX BdRingClone failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Test pattern: packet p, word w -> 0xPPPPWWWW */
    for (p = 0; p < NUM_PKTS; p++)
    {
        tx = (u32 *)(TX_BUFFER_BASE + p * BUF_STRIDE);
        for (w = 0; w < PKT_WORDS; w++)
        {
            tx[w] = ((u32)p << 16) | (u32)w;
        }
        /* The DMA reads DDR, not the CPU cache: push each segment */
        Xil_DCacheFlushRange((UINTPTR)tx, PKT_BYTES);
    }

    status = XAxiDma_BdRingAlloc(ring, NUM_PKTS, &bd_first);
    if (status != XST_SUCCESS)
    {
        xil_printf("TX BdRingAlloc failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    bd = bd_first;
    for (p = 0; p < NUM_PKTS; p++)
    {
        XAxiDma_BdSetBufAddr(bd, buf);
        status = XAxiDma_BdSetLength(bd, PKT_BYTES, ring->MaxTransferLen);
        if (status != XST_SUCCESS)
        {
            xil_printf("TX BdSetLength failed (%d)\r\n", status);
            return XST_FAILURE;
        }
        /* Stage 3: ONE packet over all descriptors:
           SOF only on the first one, EOF only on the last one */
        u32 ctrl = 0;
        if (p == 0)
        {
            ctrl |= XAXIDMA_BD_CTRL_TXSOF_MASK;
        }
        if (p == NUM_PKTS - 1)
        {
            ctrl |= XAXIDMA_BD_CTRL_TXEOF_MASK;
        }
        XAxiDma_BdSetCtrl(bd, ctrl);

        XAxiDma_BdSetId(bd, buf);

        buf += BUF_STRIDE;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS)
    {
        xil_printf("TX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS)
    {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);

    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS)
    {
        xil_printf("TX BdRingStart failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    xil_printf("TX ring: %d descriptors sent\r\n", NUM_PKTS);
    return XST_SUCCESS;
}

/* ---------------------------------------------------------------------- */
/* Compare RX against TX, segment by segment                              */
/* ---------------------------------------------------------------------- */
static int check_data(void)
{
    int errors = 0;
    int p;
    int w;

    for (p = 0; p < NUM_PKTS; p++)
    {
        u32 *tx = (u32 *)(TX_BUFFER_BASE + p * BUF_STRIDE);
        u32 *rx = (u32 *)(RX_BUFFER_BASE + p * BUF_STRIDE);

        /* The DMA wrote DDR behind the CPU's back: discard stale lines */
        Xil_DCacheInvalidateRange((UINTPTR)rx, PKT_BYTES);

        for (w = 0; w < PKT_WORDS; w++)
        {
            if (rx[w] != tx[w])
            {
                if (errors < 10)
                {
                    xil_printf("  seg %d word %d: expected 0x%08x, got 0x%08x\r\n",
                               p, w, tx[w], rx[w]);
                }
                errors++;
            }
        }
    }
    xil_printf("check_data: %d errors\r\n", errors);
    return (errors == 0) ? XST_SUCCESS : XST_FAILURE;
}

/* ---------------------------------------------------------------------- */
/* Stage 2: interrupt handling                                            */
/* ---------------------------------------------------------------------- */

/* Common work for both channels: acknowledge, collect finished BDs */
static void handle_ring_irq(XAxiDma_BdRing *ring, volatile int *done,
                            volatile int *irqs)
{
    XAxiDma_Bd *bd_first;
    XAxiDma_Bd *bd;
    u32 irq;
    int n;
    int i;

    /* Which interrupt bits are set in DMASR, then clear them (write 1) */
    irq = XAxiDma_BdRingGetIrq(ring);
    XAxiDma_BdRingAckIrq(ring, irq);
    (*irqs)++;

    if (irq & XAXIDMA_IRQ_ERROR_MASK)
    {
        dma_error = 1;
        return;
    }
    if (!(irq & (XAXIDMA_IRQ_IOC_MASK | XAXIDMA_IRQ_DELAY_MASK)))
    {
        return;
    }

    /* Same as stage 1 polling, but only when the HW tells us to */
    n = XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_first);
    bd = bd_first;
    for (i = 0; i < n; i++)
    {
        u32 sts = XAxiDma_BdGetSts(bd);
        if ((sts & XAXIDMA_BD_STS_ALL_ERR_MASK) ||
            !(sts & XAXIDMA_BD_STS_COMPLETE_MASK))
        {
            dma_error = 1;
        }
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }
    if (n > 0)
    {
        XAxiDma_BdRingFree(ring, n, bd_first);
        *done += n;
    }
}

static void tx_isr(void *callback)
{
    handle_ring_irq((XAxiDma_BdRing *)callback, &tx_done, &tx_irqs);
}

static void rx_isr(void *callback)
{
    handle_ring_irq((XAxiDma_BdRing *)callback, &rx_done, &rx_irqs);
}

/* GIC: connect IDs 61 (MM2S) and 62 (S2MM) and enable CPU interrupts */
static int setup_intr(XAxiDma *dma)
{
    XScuGic_Config *cfg;
    int status;

    cfg = XScuGic_LookupConfig(INTC_DEVICE_ID);
    if (cfg == NULL)
    {
        return XST_FAILURE;
    }
    status = XScuGic_CfgInitialize(&Intc, cfg, cfg->CpuBaseAddress);
    if (status != XST_SUCCESS)
    {
        return XST_FAILURE;
    }

    /* Priority 0xA0, rising-edge trigger (0x3) */
    XScuGic_SetPriorityTriggerType(&Intc, TX_INTR_ID, 0xA0, 0x3);
    XScuGic_SetPriorityTriggerType(&Intc, RX_INTR_ID, 0xA0, 0x3);

    /* The ring pointer is passed to the ISR as 'callback' */
    status = XScuGic_Connect(&Intc, TX_INTR_ID, (Xil_InterruptHandler)tx_isr,
                             XAxiDma_GetTxRing(dma));
    if (status != XST_SUCCESS)
    {
        return XST_FAILURE;
    }
    status = XScuGic_Connect(&Intc, RX_INTR_ID, (Xil_InterruptHandler)rx_isr,
                             XAxiDma_GetRxRing(dma));
    if (status != XST_SUCCESS)
    {
        return XST_FAILURE;
    }
    XScuGic_Enable(&Intc, TX_INTR_ID);
    XScuGic_Enable(&Intc, RX_INTR_ID);

    /* Route the ARM IRQ exception to the GIC driver and enable it */
    Xil_ExceptionInit();
    Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_INT,
                                 (Xil_ExceptionHandler)XScuGic_InterruptHandler,
                                 &Intc);
    Xil_ExceptionEnable();

    xil_printf("GIC: TX IRQ %d, RX IRQ %d, coalescing %d\r\n",
               TX_INTR_ID, RX_INTR_ID, COALESCE_COUNT);
    return XST_SUCCESS;
}

/* ---------------------------------------------------------------------- */
/* Stage 3: read the RX descriptors straight from DDR                     */
/* ---------------------------------------------------------------------- */
static void dump_rx_bds(void)
{
    int i;

    /* The DMA wrote the STATUS words: invalidate before reading them */
    Xil_DCacheInvalidateRange(RX_BD_SPACE_BASE,
                              NUM_PKTS * XAXIDMA_BD_MINIMUM_ALIGNMENT);

    for (i = 0; i < NUM_PKTS; i++)
    {
        UINTPTR bd = RX_BD_SPACE_BASE + i * XAXIDMA_BD_MINIMUM_ALIGNMENT;
        u32 sts = Xil_In32(bd + XAXIDMA_BD_STS_OFFSET);

        xil_printf("RX BD %d @0x%08x: STATUS 0x%08x  SOF=%d EOF=%d  %d bytes\r\n",
                   i, (u32)bd, sts,
                   (sts & XAXIDMA_BD_STS_RXSOF_MASK) ? 1 : 0,
                   (sts & XAXIDMA_BD_STS_RXEOF_MASK) ? 1 : 0,
                   (int)(sts & 0x007FFFFF));
    }
}
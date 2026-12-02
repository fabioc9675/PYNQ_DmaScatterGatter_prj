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

#define POLL_TIMEOUT 10000000U

static XAxiDma AxiDma;

static int setup_rx(XAxiDma *dma);
static int setup_tx_and_send(XAxiDma *dma);
static int wait_done(XAxiDma_BdRing *ring, int expected, const char *name);
static int check_data(void);

int main(void)
{
    XAxiDma_Config *cfg;
    int status;

    xil_printf("\r\n=== AXI DMA SG loopback (polling) ===\r\n");

    /* 1. Initialize the driver and make sure the core has SG enabled */
    cfg = XAxiDma_LookupConfig(XPAR_AXI_DMA_0_DEVICE_ID);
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

    /* 2. RX first: the receiver must be ready before data leaves MM2S */
    status = setup_rx(&AxiDma);
    if (status != XST_SUCCESS)
    {
        xil_printf("ERROR: setup_rx failed\r\n");
        return XST_FAILURE;
    }

    /* 3. Fill TX buffers and start the TX chain */
    status = setup_tx_and_send(&AxiDma);
    if (status != XST_SUCCESS)
    {
        xil_printf("ERROR: setup_tx_and_send failed\r\n");
        return XST_FAILURE;
    }

    /* 4. Poll until all descriptors are completed by the hardware */
    if (wait_done(XAxiDma_GetTxRing(&AxiDma), NUM_PKTS, "TX") != XST_SUCCESS)
    {
        return XST_FAILURE;
    }
    if (wait_done(XAxiDma_GetRxRing(&AxiDma), NUM_PKTS, "RX") != XST_SUCCESS)
    {
        return XST_FAILURE;
    }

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
    for (i = 0; i < NUM_PKTS * PKT_WORDS; i++)
    {
        rx[i] = 0;
    }
    Xil_DCacheFlushRange(RX_BUFFER_BASE, TOTAL_BYTES);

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

        buf += PKT_BYTES;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    /* Hand the descriptors to the HW (flushes them from cache) ... */
    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS)
    {
        xil_printf("RX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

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
        for (w = 0; w < PKT_WORDS; w++)
        {
            tx[p * PKT_WORDS + w] = ((u32)p << 16) | (u32)w;
        }
    }
    /* The DMA reads DDR, not the CPU cache: push the data to DDR */
    Xil_DCacheFlushRange(TX_BUFFER_BASE, TOTAL_BYTES);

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
        /* 1 packet = 1 descriptor: it is both start and end of frame */
        XAxiDma_BdSetCtrl(bd, XAXIDMA_BD_CTRL_TXSOF_MASK |
                                  XAXIDMA_BD_CTRL_TXEOF_MASK);
        XAxiDma_BdSetId(bd, buf);

        buf += PKT_BYTES;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS)
    {
        xil_printf("TX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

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
/* Poll a ring until 'expected' descriptors are completed                 */
/* ---------------------------------------------------------------------- */
static int wait_done(XAxiDma_BdRing *ring, int expected, const char *name)
{
    XAxiDma_Bd *bd_first;
    XAxiDma_Bd *bd;
    u32 timeout = POLL_TIMEOUT;
    int done = 0;
    int n;
    int i;

    while (done < expected)
    {
        /* Descriptors the HW has finished (Cmplt bit set) */
        n = XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_first);

        if (n == 0)
        {
            if (--timeout == 0)
            {
                xil_printf("%s: TIMEOUT, only %d/%d completed\r\n",
                           name, done, expected);
                return XST_FAILURE;
            }
            continue;
        }

        bd = bd_first;
        for (i = 0; i < n; i++)
        {
            u32 sts = XAxiDma_BdGetSts(bd);
            u32 len = XAxiDma_BdGetActualLength(bd, ring->MaxTransferLen);

            if ((sts & XAXIDMA_BD_STS_ALL_ERR_MASK) ||
                !(sts & XAXIDMA_BD_STS_COMPLETE_MASK))
            {
                xil_printf("%s: BD error, status 0x%08x\r\n", name, sts);
                return XST_FAILURE;
            }
            xil_printf("%s BD %d: buf 0x%08x, %d bytes, status 0x%08x\r\n",
                       name, done + i, (u32)XAxiDma_BdGetId(bd), len, sts);

            bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
        }

        /* Give the descriptors back to the ring so they can be reused */
        if (XAxiDma_BdRingFree(ring, n, bd_first) != XST_SUCCESS)
        {
            xil_printf("%s: BdRingFree failed\r\n", name);
            return XST_FAILURE;
        }
        done += n;
    }

    xil_printf("%s: %d/%d descriptors completed\r\n", name, done, expected);
    return XST_SUCCESS;
}

/* ---------------------------------------------------------------------- */
/* Compare RX against TX                                                  */
/* ---------------------------------------------------------------------- */
static int check_data(void)
{
    u32 *tx = (u32 *)TX_BUFFER_BASE;
    u32 *rx = (u32 *)RX_BUFFER_BASE;
    int errors = 0;
    int i;

    /* The DMA wrote DDR behind the CPU's back: discard stale cache lines */
    Xil_DCacheInvalidateRange(RX_BUFFER_BASE, TOTAL_BYTES);

    for (i = 0; i < NUM_PKTS * PKT_WORDS; i++)
    {
        if (rx[i] != tx[i])
        {
            if (errors < 10)
            {
                xil_printf("  word %d: expected 0x%08x, got 0x%08x\r\n",
                           i, tx[i], rx[i]);
            }
            errors++;
        }
    }
    xil_printf("check_data: %d errors\r\n", errors);
    return (errors == 0) ? XST_SUCCESS : XST_FAILURE;
}
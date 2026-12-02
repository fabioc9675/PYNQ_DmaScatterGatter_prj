# 3. Aplicación bare-metal en Vitis: Scatter-Gather paso a paso

Aquí está el código completo, por etapas y por bloques. Créalo en
`Vitis/dma_sg_app/src/main.c` copiando los bloques **en el orden en que aparecen**: al terminar
la etapa 1 tienes un programa completo que compila.

## 3.0 Preparar el workspace

Sigue [Vitis/README.md](../Vitis/README.md): `xsct.bat platform.tcl` y `xsct.bat app.tcl`.

Datos de tu hardware (salen de `xparameters.h` del BSP):

| Qué | Macro | Valor |
|---|---|---|
| Device ID del DMA | `XPAR_AXIDMA_0_DEVICE_ID` | 0 |
| Base de registros | `XPAR_AXIDMA_0_BASEADDR` | `0x4040_0000` |
| IRQ MM2S | `XPAR_FABRIC_AXIDMA_0_MM2S_INTROUT_VEC_ID` | 61 |
| IRQ S2MM | `XPAR_FABRIC_AXIDMA_0_S2MM_INTROUT_VEC_ID` | 62 |
| Ancho de longitud | `XPAR_AXI_DMA_0_SG_LENGTH_WIDTH` | 23 bits |
| DDR visible | `XPAR_PS7_DDR_0_S_AXI_BASEADDR` … `HIGHADDR` | `0x0010_0000` … `0x1FFF_FFFF` |

## 3.1 Mapa de memoria de la prueba

El programa (`lscript.ld`) vive al inicio de la DDR. Pon las estructuras del DMA lejos de él,
en direcciones fijas (fácil de inspeccionar con el debugger):

| Región | Dirección sugerida | Contenido |
|---|---|---|
| BDs TX (MM2S) | `0x1000_0000` | Anillo de descriptores de transmisión |
| BDs RX (S2MM) | `0x1001_0000` | Anillo de descriptores de recepción |
| Buffers TX | `0x1100_0000` | Datos a enviar |
| Buffers RX | `0x1200_0000` | Datos recibidos |

Los descriptores deben estar alineados a 64 bytes (`XAXIDMA_BD_MINIMUM_ALIGNMENT`): en 64 KB
caben 1024 descriptores por anillo.

## 3.2 Referencia: la API del driver `xaxidma` (modo SG)

Incluye `xaxidma.h`, `xil_cache.h`, `xparameters.h`. El driver maneja los descriptores como un
**anillo** (`XAxiDma_BdRing`) por canal:

| Paso | Función |
|---|---|
| Inicializar | `XAxiDma_LookupConfig`, `XAxiDma_CfgInitialize`, verificar `XAxiDma_HasSg` |
| Obtener los anillos | `XAxiDma_GetTxRing(&dma)`, `XAxiDma_GetRxRing(&dma)` |
| Calcular cuántos BDs caben | `XAxiDma_BdRingCntCalc(alineación, tamaño_región)` |
| Crear el anillo en memoria | `XAxiDma_BdRingCreate(ring, phys, virt, alineación, n_bds)` |
| Plantilla vacía para todos los BDs | `XAxiDma_BdClear(&tpl)` + `XAxiDma_BdRingClone(ring, &tpl)` |
| Reservar BDs | `XAxiDma_BdRingAlloc(ring, n, &bd_ptr)` |
| Configurar cada BD | `XAxiDma_BdSetBufAddr`, `XAxiDma_BdSetLength`, `XAxiDma_BdSetCtrl` (SOF/EOF, solo TX), `XAxiDma_BdSetId` |
| Avanzar al siguiente BD | `XAxiDma_BdRingNext(ring, bd)` |
| Entregar al hardware | `XAxiDma_BdRingToHw(ring, n, bd_ptr)` |
| Arrancar el canal | `XAxiDma_BdRingStart(ring)` |
| Recoger los terminados | `XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_ptr)` |
| Leer estado / longitud | `XAxiDma_BdGetSts`, `XAxiDma_BdGetActualLength` |
| Devolver BDs al anillo | `XAxiDma_BdRingFree(ring, n, bd_ptr)` |

Relaciona cada función con lo que vimos en la teoría: `BdRingToHw` + `BdRingStart` terminan
escribiendo **CURDESC**, **DMACR.RS** y **TAILDESC**.

## 3.3 Etapa 1 — Loopback con polling (sin interrupciones)

Objetivo: enviar **8 paquetes de 1 KB** (un descriptor por paquete) y recibirlos en 8 buffers RX.

### Bloque 1 — Cabecera: includes, mapa de memoria y prototipos

Incluye el driver del DMA (`xaxidma.h`) y las funciones de caché. Las direcciones fijas en DDR son las de la tabla 3.1.

```c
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
#define TX_BD_SPACE_BASE   0x10000000U   /* TX descriptor ring          */
#define RX_BD_SPACE_BASE   0x10010000U   /* RX descriptor ring          */
#define BD_SPACE_SIZE      0x00010000U   /* 64 KB per ring              */
#define TX_BUFFER_BASE     0x11000000U   /* data to send                */
#define RX_BUFFER_BASE     0x12000000U   /* received data               */

#define NUM_PKTS           8
#define PKT_BYTES          1024
#define PKT_WORDS          (PKT_BYTES / 4)
#define TOTAL_BYTES        (NUM_PKTS * PKT_BYTES)

#define POLL_TIMEOUT       10000000U

static XAxiDma AxiDma;

static int setup_rx(XAxiDma *dma);
static int setup_tx_and_send(XAxiDma *dma);
static int wait_done(XAxiDma_BdRing *ring, int expected, const char *name);
static int check_data(void);
```

### Bloque 2 — `main()`

Orden clave: **RX se arma antes que TX**, para que el receptor esté listo cuando salgan los datos del loopback. Después se hace polling de ambos anillos y se comparan los datos.

```c
int main(void)
{
    XAxiDma_Config *cfg;
    int status;

    xil_printf("\r\n=== AXI DMA SG loopback (polling) ===\r\n");

    /* 1. Initialize the driver and make sure the core has SG enabled */
    cfg = XAxiDma_LookupConfig(XPAR_AXIDMA_0_DEVICE_ID);
    if (cfg == NULL) {
        xil_printf("ERROR: no config for DMA %d\r\n", XPAR_AXIDMA_0_DEVICE_ID);
        return XST_FAILURE;
    }
    status = XAxiDma_CfgInitialize(&AxiDma, cfg);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: CfgInitialize failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    if (!XAxiDma_HasSg(&AxiDma)) {
        xil_printf("ERROR: DMA is not in Scatter-Gather mode\r\n");
        return XST_FAILURE;
    }

    /* 2. RX first: the receiver must be ready before data leaves MM2S */
    status = setup_rx(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_rx failed\r\n");
        return XST_FAILURE;
    }

    /* 3. Fill TX buffers and start the TX chain */
    status = setup_tx_and_send(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_tx_and_send failed\r\n");
        return XST_FAILURE;
    }

    /* 4. Poll until all descriptors are completed by the hardware */
    if (wait_done(XAxiDma_GetTxRing(&AxiDma), NUM_PKTS, "TX") != XST_SUCCESS) {
        return XST_FAILURE;
    }
    if (wait_done(XAxiDma_GetRxRing(&AxiDma), NUM_PKTS, "RX") != XST_SUCCESS) {
        return XST_FAILURE;
    }

    /* 5. Compare received data with sent data */
    if (check_data() != XST_SUCCESS) {
        xil_printf("FAIL: data mismatch\r\n");
        return XST_FAILURE;
    }

    xil_printf("PASS: %d packets of %d bytes received correctly\r\n",
               NUM_PKTS, PKT_BYTES);
    return XST_SUCCESS;
}
```

### Bloque 3 — `setup_rx()` — anillo de recepción (S2MM)

Crea el anillo de descriptores RX en `0x1001_0000`, apunta cada descriptor a un buffer de 1 KB y arranca el canal. `BdRingStart` es lo que escribe CURDESC, `DMACR.RS=1` y TAILDESC. Antes de entregar los buffers se hace *flush* para que ninguna línea de caché sucia sobrescriba después lo que escriba el DMA.

```c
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
    if (status != XST_SUCCESS) {
        xil_printf("RX BdRingCreate failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Start every descriptor from an all-zero template */
    XAxiDma_BdClear(&tpl);
    status = XAxiDma_BdRingClone(ring, &tpl);
    if (status != XST_SUCCESS) {
        xil_printf("RX BdRingClone failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Clear RX buffers and push them to DDR, so no dirty cache line
       is written back on top of the data the DMA will write later */
    for (i = 0; i < NUM_PKTS * PKT_WORDS; i++) {
        rx[i] = 0;
    }
    Xil_DCacheFlushRange(RX_BUFFER_BASE, TOTAL_BYTES);

    /* Reserve NUM_PKTS descriptors and point each one to its buffer */
    status = XAxiDma_BdRingAlloc(ring, NUM_PKTS, &bd_first);
    if (status != XST_SUCCESS) {
        xil_printf("RX BdRingAlloc failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    bd = bd_first;
    for (i = 0; i < NUM_PKTS; i++) {
        XAxiDma_BdSetBufAddr(bd, buf);
        status = XAxiDma_BdSetLength(bd, PKT_BYTES, ring->MaxTransferLen);
        if (status != XST_SUCCESS) {
            xil_printf("RX BdSetLength failed (%d)\r\n", status);
            return XST_FAILURE;
        }
        XAxiDma_BdSetCtrl(bd, 0);      /* RX: SOF/EOF are set by the HW */
        XAxiDma_BdSetId(bd, buf);      /* our own tag: the buffer address */

        buf += PKT_BYTES;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    /* Hand the descriptors to the HW (flushes them from cache) ... */
    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS) {
        xil_printf("RX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* ... and start: writes CURDESC, DMACR.RS=1 and TAILDESC */
    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
        xil_printf("RX BdRingStart failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    xil_printf("RX ring: %d descriptors available, %d armed\r\n", n_bds, NUM_PKTS);
    return XST_SUCCESS;
}
```

### Bloque 4 — `setup_tx_and_send()` — anillo de transmisión (MM2S)

Igual que RX, pero llena los buffers con un patrón (`0xPPPPWWWW`: paquete, palabra), hace *flush* para que el DMA lea los datos reales desde DDR y marca cada descriptor con **SOF y EOF**, porque aquí cada paquete ocupa exactamente un descriptor.

```c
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
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingCreate failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    XAxiDma_BdClear(&tpl);
    status = XAxiDma_BdRingClone(ring, &tpl);
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingClone failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Test pattern: packet p, word w -> 0xPPPPWWWW */
    for (p = 0; p < NUM_PKTS; p++) {
        for (w = 0; w < PKT_WORDS; w++) {
            tx[p * PKT_WORDS + w] = ((u32)p << 16) | (u32)w;
        }
    }
    /* The DMA reads DDR, not the CPU cache: push the data to DDR */
    Xil_DCacheFlushRange(TX_BUFFER_BASE, TOTAL_BYTES);

    status = XAxiDma_BdRingAlloc(ring, NUM_PKTS, &bd_first);
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingAlloc failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    bd = bd_first;
    for (p = 0; p < NUM_PKTS; p++) {
        XAxiDma_BdSetBufAddr(bd, buf);
        status = XAxiDma_BdSetLength(bd, PKT_BYTES, ring->MaxTransferLen);
        if (status != XST_SUCCESS) {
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
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingStart failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    xil_printf("TX ring: %d descriptors sent\r\n", NUM_PKTS);
    return XST_SUCCESS;
}
```

### Bloque 5 — `wait_done()` — esperar a que el hardware complete los descriptores

`XAxiDma_BdRingFromHw` devuelve los descriptores que el hardware ya marcó con el bit `Cmplt`. Se revisan los bits de error del `Status`, se imprime cada uno y se devuelven al anillo con `BdRingFree`.

```c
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

    while (done < expected) {
        /* Descriptors the HW has finished (Cmplt bit set) */
        n = XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_first);

        if (n == 0) {
            if (--timeout == 0) {
                xil_printf("%s: TIMEOUT, only %d/%d completed\r\n",
                           name, done, expected);
                return XST_FAILURE;
            }
            continue;
        }

        bd = bd_first;
        for (i = 0; i < n; i++) {
            u32 sts = XAxiDma_BdGetSts(bd);
            u32 len = XAxiDma_BdGetActualLength(bd, ring->MaxTransferLen);

            if ((sts & XAXIDMA_BD_STS_ALL_ERR_MASK) ||
                !(sts & XAXIDMA_BD_STS_COMPLETE_MASK)) {
                xil_printf("%s: BD error, status 0x%08x\r\n", name, sts);
                return XST_FAILURE;
            }
            xil_printf("%s BD %d: buf 0x%08x, %d bytes, status 0x%08x\r\n",
                       name, done + i, (u32)XAxiDma_BdGetId(bd), len, sts);

            bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
        }

        /* Give the descriptors back to the ring so they can be reused */
        if (XAxiDma_BdRingFree(ring, n, bd_first) != XST_SUCCESS) {
            xil_printf("%s: BdRingFree failed\r\n", name);
            return XST_FAILURE;
        }
        done += n;
    }

    xil_printf("%s: %d/%d descriptors completed\r\n", name, done, expected);
    return XST_SUCCESS;
}
```

### Bloque 6 — `check_data()` — comparar RX contra TX

El DMA escribió la DDR sin pasar por la caché del ARM: hay que **invalidar** la caché de los buffers RX antes de leerlos; si no, se leen datos viejos.

```c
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

    for (i = 0; i < NUM_PKTS * PKT_WORDS; i++) {
        if (rx[i] != tx[i]) {
            if (errors < 10) {
                xil_printf("  word %d: expected 0x%08x, got 0x%08x\r\n",
                           i, tx[i], rx[i]);
            }
            errors++;
        }
    }
    xil_printf("check_data: %d errors\r\n", errors);
    return (errors == 0) ? XST_SUCCESS : XST_FAILURE;
}
```

### Compilar

En Git Bash:

```bash
cd /c/GitHub/PYNQ_DmaScatterGatter_prj/Vitis
export PATH="/c/Xilinx/Vitis/2022.2/bin:$PATH"
xsct.bat -eval "setws .; app build -name dma_sg_app"
```

### Ejecutar y qué esperar

Con la placa en modo JTAG y un terminal serie abierto a 115200, desde `Vitis/` ejecuta `xsct.bat run.tcl` (ver [Vitis/README.md](../Vitis/README.md)).
La salida debería ser parecida a:

```
=== AXI DMA SG loopback (polling) ===
RX ring: 1024 descriptors available, 8 armed
TX ring: 8 descriptors sent
TX BD 0: buf 0x11000000, 1024 bytes, status 0x80000400
...
TX: 8/8 descriptors completed
RX BD 0: buf 0x12000000, 1024 bytes, status 0x8C000400
...
RX: 8/8 descriptors completed
check_data: 0 errors
PASS: 8 packets of 1024 bytes received correctly
```

Cómo leer el `status` (palabra STATUS del descriptor, ver [00_teoria_sg.md](00_teoria_sg.md)):

- `0x8000_0000` → bit 31 **Cmplt**: el DMA terminó ese descriptor.
- `0x0C00_0000` (solo RX) → bits 27/26 **RXSOF/RXEOF**: el paquete empezó y terminó en este
  descriptor, gracias a `TLAST` que propaga la FIFO.
- `0x0000_0400` → 1024 bytes transferidos.

## 3.4 Etapa 2 — Interrupciones (próximamente)

Cuando la etapa 1 pase en la placa, añadimos aquí los bloques para el GIC (IDs 61 y 62) y el
*coalescing* de interrupciones.

## 3.5 Etapa 3 — Scatter de verdad (próximamente)

Un solo paquete repartido en varios descriptores con buffers no contiguos (SOF en el primero,
EOF en el último).

## Checklist

- [ ] Etapa 1: 8/8 paquetes correctos por polling.
- [ ] Etapa 2: mismas pruebas con interrupciones; coalescing medido.
- [ ] Etapa 3: un paquete en varios BDs, SOF/EOF verificados en RX.

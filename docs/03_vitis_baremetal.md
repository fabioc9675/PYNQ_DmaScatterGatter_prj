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
Salida obtenida en la PYNQ-Z2:

```
=== AXI DMA SG loopback (polling) ===
RX ring: 1024 descriptors available, 8 armed
TX ring: 8 descriptors sent
TX BD 0: buf 0x11000000, 1024 bytes, status 0x80000000
...
TX: 8/8 descriptors completed
RX BD 0: buf 0x12000000, 1024 bytes, status 0x8C000000
...
RX: 8/8 descriptors completed
check_data: 0 errors
PASS: 8 packets of 1024 bytes received correctly
```

Cómo leer el `status` (palabra STATUS del descriptor, ver [00_teoria_sg.md](00_teoria_sg.md)):

- `0x8000_0000` → bit 31 **Cmplt**: el DMA terminó ese descriptor.
- `0x0C00_0000` (solo RX) → bits 27/26 **RXSOF/RXEOF**: el paquete empezó y terminó en este
  descriptor, gracias a `TLAST` que propaga la FIFO.
- La longitud **no** aparece en `status`: `XAxiDma_BdGetSts` enmascara la palabra con
  `XAXIDMA_BD_STS_ALL_MASK = 0xFC000000` (solo bits de estado). Los bytes transferidos
  (bits 25..0) se leen con `XAxiDma_BdGetActualLength` → los `1024 bytes` de cada línea.

## 3.4 Etapa 2 — Interrupciones y coalescing

Objetivo: el CPU ya no hace polling. El DMA avisa por interrupción (IDs **61** MM2S y **62**
S2MM en el GIC) y los *handlers* recogen los descriptores terminados. Con **coalescing** el DMA
espera a completar `COALESCE_COUNT` **paquetes** antes de interrumpir. Ojo: cuenta paquetes
(descriptores con EOF), no descriptores. En esta etapa da igual, porque cada descriptor es un
paquete; en la etapa 3 deja de dar igual.

Son 6 cambios sobre tu `main.c` de la etapa 1:

### Cambio 1 — Includes

Agrega estas dos líneas debajo de `#include "xstatus.h"`:

```c
#include "xscugic.h"
#include "xil_exception.h"
```

### Cambio 2 — Definiciones, variables y prototipos

Agrega este bloque debajo del prototipo `static int check_data(void);`. Y **borra** el prototipo
`static int wait_done(...)`, porque en esta etapa ya no se usa.

```c
/* ---------------------------------------------------------------------- */
/* Stage 2: interrupts                                                    */
/* ---------------------------------------------------------------------- */
#define INTC_DEVICE_ID     XPAR_SCUGIC_SINGLE_DEVICE_ID
#define TX_INTR_ID         XPAR_FABRIC_AXIDMA_0_MM2S_INTROUT_VEC_ID  /* 61 */
#define RX_INTR_ID         XPAR_FABRIC_AXIDMA_0_S2MM_INTROUT_VEC_ID  /* 62 */

/* Interrupt coalescing: one interrupt every COALESCE_COUNT completed
   PACKETS (descriptors with EOF), 1..255. Here 1 packet = 1 descriptor.
   Try 1 and NUM_PKTS and compare the counters. */
#define COALESCE_COUNT     NUM_PKTS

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
```

`volatile` es obligatorio: esas variables las cambian los *handlers* "por detrás" de `main()`;
sin `volatile` el compilador puede dejar el `while` de espera leyendo un valor viejo para siempre.

### Cambio 3 — Habilitar interrupciones en cada anillo

En **`setup_rx()`** y también en **`setup_tx_and_send()`**, pega esto justo **antes** de la línea
`status = XAxiDma_BdRingStart(ring);`:

```c
    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS) {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);
```

### Cambio 4 — Nuevo `main()`

Reemplaza tu `main()` completo por este. Lo nuevo: configura el GIC **antes** de arrancar el DMA
y, en vez de `wait_done()`, espera a que los contadores de los *handlers* lleguen a 8.

```c
int main(void)
{
    XAxiDma_Config *cfg;
    u32 timeout = POLL_TIMEOUT;
    int status;

    xil_printf("\r\n=== AXI DMA SG loopback (interrupts) ===\r\n");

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

    /* 2. Interrupt controller BEFORE starting the DMA */
    status = setup_intr(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_intr failed\r\n");
        return XST_FAILURE;
    }

    /* 3. RX first, then TX (same as stage 1) */
    status = setup_rx(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_rx failed\r\n");
        return XST_FAILURE;
    }
    status = setup_tx_and_send(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_tx_and_send failed\r\n");
        return XST_FAILURE;
    }

    /* 4. The CPU is free now: the ISRs count the completed descriptors */
    while ((tx_done < NUM_PKTS || rx_done < NUM_PKTS) && !dma_error) {
        if (--timeout == 0) {
            xil_printf("TIMEOUT: TX %d/%d, RX %d/%d\r\n",
                       tx_done, NUM_PKTS, rx_done, NUM_PKTS);
            return XST_FAILURE;
        }
    }
    if (dma_error) {
        xil_printf("ERROR: the DMA reported an error\r\n");
        return XST_FAILURE;
    }

    xil_printf("TX: %d descriptors, %d interrupts\r\n", tx_done, tx_irqs);
    xil_printf("RX: %d descriptors, %d interrupts\r\n", rx_done, rx_irqs);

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

### Cambio 5 — Borrar `wait_done()`

Borra la función `wait_done()` completa (el bloque 5 de la etapa 1, con su comentario).
Su trabajo ahora lo hace `handle_ring_irq()`.

### Cambio 6 — Handlers y configuración del GIC

Pega esto al **final** del archivo:

```c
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

    if (irq & XAXIDMA_IRQ_ERROR_MASK) {
        dma_error = 1;
        return;
    }
    if (!(irq & (XAXIDMA_IRQ_IOC_MASK | XAXIDMA_IRQ_DELAY_MASK))) {
        return;
    }

    /* Same as stage 1 polling, but only when the HW tells us to */
    n = XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_first);
    bd = bd_first;
    for (i = 0; i < n; i++) {
        u32 sts = XAxiDma_BdGetSts(bd);
        if ((sts & XAXIDMA_BD_STS_ALL_ERR_MASK) ||
            !(sts & XAXIDMA_BD_STS_COMPLETE_MASK)) {
            dma_error = 1;
        }
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }
    if (n > 0) {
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
    if (cfg == NULL) {
        return XST_FAILURE;
    }
    status = XScuGic_CfgInitialize(&Intc, cfg, cfg->CpuBaseAddress);
    if (status != XST_SUCCESS) {
        return XST_FAILURE;
    }

    /* Priority 0xA0, rising-edge trigger (0x3) */
    XScuGic_SetPriorityTriggerType(&Intc, TX_INTR_ID, 0xA0, 0x3);
    XScuGic_SetPriorityTriggerType(&Intc, RX_INTR_ID, 0xA0, 0x3);

    /* The ring pointer is passed to the ISR as 'callback' */
    status = XScuGic_Connect(&Intc, TX_INTR_ID, (Xil_InterruptHandler)tx_isr,
                             XAxiDma_GetTxRing(dma));
    if (status != XST_SUCCESS) {
        return XST_FAILURE;
    }
    status = XScuGic_Connect(&Intc, RX_INTR_ID, (Xil_InterruptHandler)rx_isr,
                             XAxiDma_GetRxRing(dma));
    if (status != XST_SUCCESS) {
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
```

### Compilar, ejecutar y qué esperar

Igual que en la etapa 1:

```bash
xsct.bat -eval "setws .; app build -name dma_sg_app"
xsct.bat run.tcl
```

Con `COALESCE_COUNT = NUM_PKTS` (8) deberías ver **una sola interrupción por canal**:

```
=== AXI DMA SG loopback (interrupts) ===
GIC: TX IRQ 61, RX IRQ 62, coalescing 8
RX ring: 1024 descriptors available, 8 armed
TX ring: 8 descriptors sent
TX: 8 descriptors, 1 interrupts
RX: 8 descriptors, 1 interrupts
check_data: 0 errors
PASS: 8 packets of 1024 bytes received correctly
```

Experimento: cambia `#define COALESCE_COUNT NUM_PKTS` por `#define COALESCE_COUNT 1`, recompila
y ejecuta. Ahora el DMA pide interrupción en cada paquete (aquí, cada descriptor): verás **más interrupciones**
(hasta 8 por canal; pueden ser menos si un *handler* alcanza a recoger varios descriptores ya
terminados en una sola llamada). Esa es la ventaja del coalescing: menos interrupciones para
el mismo trabajo.

<details>
<summary>Archivo <code>main.c</code> completo de la etapa 2 (para comparar con el tuyo)</summary>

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
#include "xscugic.h"
#include "xil_exception.h"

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
static int check_data(void);

/* ---------------------------------------------------------------------- */
/* Stage 2: interrupts                                                    */
/* ---------------------------------------------------------------------- */
#define INTC_DEVICE_ID     XPAR_SCUGIC_SINGLE_DEVICE_ID
#define TX_INTR_ID         XPAR_FABRIC_AXIDMA_0_MM2S_INTROUT_VEC_ID  /* 61 */
#define RX_INTR_ID         XPAR_FABRIC_AXIDMA_0_S2MM_INTROUT_VEC_ID  /* 62 */

/* Interrupt coalescing: one interrupt every COALESCE_COUNT completed
   PACKETS (descriptors with EOF), 1..255. Here 1 packet = 1 descriptor.
   Try 1 and NUM_PKTS and compare the counters. */
#define COALESCE_COUNT     NUM_PKTS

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

int main(void)
{
    XAxiDma_Config *cfg;
    u32 timeout = POLL_TIMEOUT;
    int status;

    xil_printf("\r\n=== AXI DMA SG loopback (interrupts) ===\r\n");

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

    /* 2. Interrupt controller BEFORE starting the DMA */
    status = setup_intr(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_intr failed\r\n");
        return XST_FAILURE;
    }

    /* 3. RX first, then TX (same as stage 1) */
    status = setup_rx(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_rx failed\r\n");
        return XST_FAILURE;
    }
    status = setup_tx_and_send(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_tx_and_send failed\r\n");
        return XST_FAILURE;
    }

    /* 4. The CPU is free now: the ISRs count the completed descriptors */
    while ((tx_done < NUM_PKTS || rx_done < NUM_PKTS) && !dma_error) {
        if (--timeout == 0) {
            xil_printf("TIMEOUT: TX %d/%d, RX %d/%d\r\n",
                       tx_done, NUM_PKTS, rx_done, NUM_PKTS);
            return XST_FAILURE;
        }
    }
    if (dma_error) {
        xil_printf("ERROR: the DMA reported an error\r\n");
        return XST_FAILURE;
    }

    xil_printf("TX: %d descriptors, %d interrupts\r\n", tx_done, tx_irqs);
    xil_printf("RX: %d descriptors, %d interrupts\r\n", rx_done, rx_irqs);

    /* 5. Compare received data with sent data */
    if (check_data() != XST_SUCCESS) {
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
    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS) {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);
    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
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

    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS) {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);
    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingStart failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    xil_printf("TX ring: %d descriptors sent\r\n", NUM_PKTS);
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

    if (irq & XAXIDMA_IRQ_ERROR_MASK) {
        dma_error = 1;
        return;
    }
    if (!(irq & (XAXIDMA_IRQ_IOC_MASK | XAXIDMA_IRQ_DELAY_MASK))) {
        return;
    }

    /* Same as stage 1 polling, but only when the HW tells us to */
    n = XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_first);
    bd = bd_first;
    for (i = 0; i < n; i++) {
        u32 sts = XAxiDma_BdGetSts(bd);
        if ((sts & XAXIDMA_BD_STS_ALL_ERR_MASK) ||
            !(sts & XAXIDMA_BD_STS_COMPLETE_MASK)) {
            dma_error = 1;
        }
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }
    if (n > 0) {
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
    if (cfg == NULL) {
        return XST_FAILURE;
    }
    status = XScuGic_CfgInitialize(&Intc, cfg, cfg->CpuBaseAddress);
    if (status != XST_SUCCESS) {
        return XST_FAILURE;
    }

    /* Priority 0xA0, rising-edge trigger (0x3) */
    XScuGic_SetPriorityTriggerType(&Intc, TX_INTR_ID, 0xA0, 0x3);
    XScuGic_SetPriorityTriggerType(&Intc, RX_INTR_ID, 0xA0, 0x3);

    /* The ring pointer is passed to the ISR as 'callback' */
    status = XScuGic_Connect(&Intc, TX_INTR_ID, (Xil_InterruptHandler)tx_isr,
                             XAxiDma_GetTxRing(dma));
    if (status != XST_SUCCESS) {
        return XST_FAILURE;
    }
    status = XScuGic_Connect(&Intc, RX_INTR_ID, (Xil_InterruptHandler)rx_isr,
                             XAxiDma_GetRxRing(dma));
    if (status != XST_SUCCESS) {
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
```

</details>

## 3.5 Etapa 3 — Scatter de verdad: un paquete en varios descriptores

Objetivo: enviar **un solo paquete de 8 KB** repartido en los 8 descriptores, con buffers
**no contiguos** (uno cada 64 KB). Del lado RX, el S2MM reparte ese paquete en los 8
descriptores RX y marca **RXSOF solo en el primero y RXEOF solo en el último**. Al final se
leen los descriptores RX directamente de la DDR para verlo.

Son cambios sobre tu `main.c` de la etapa 2. Primero haz commit de la etapa 2.

### Cambio 1 — Título del programa

En `main()`, cambia el texto del primer `xil_printf`:

```c
xil_printf("\r\n=== AXI DMA SG: one packet over %d descriptors ===\r\n",
               NUM_PKTS);
```

### Cambio 2 — Include para leer memoria

Agrega esta línea debajo de `#include "xil_exception.h"`:

```c
#include "xil_exception.h"
#include "xil_io.h"
```

### Cambio 3 — Separación entre buffers

Agrega este `#define` debajo de `#define TOTAL_BYTES ...`. Ahora `NUM_PKTS` significa "número de descriptores" y cada buffer queda a 64 KB del anterior: los datos ya **no** son contiguos en memoria.

```c
#define TOTAL_BYTES        (NUM_PKTS * PKT_BYTES)

/* Stage 3: buffers are NOT contiguous: one segment every 64 KB */
#define BUF_STRIDE         0x00010000U
```

### Cambio 4 — Coalescing: el contador es de paquetes

**Importante.** El umbral de coalescing cuenta **paquetes** (descriptores con EOF), no descriptores: el DMA solo genera el evento de interrupción al terminar un descriptor con EOF. Ahora hay **un solo paquete**, así que con el umbral en 8 la interrupción no llegaría nunca y el programa terminaría en `TIMEOUT: TX 0/8, RX 0/8`. Cambia el `#define COALESCE_COUNT` (y su comentario) por:

```c
/* Interrupt coalescing counts PACKETS (descriptors with EOF), not
   descriptors. Stage 3 sends ONE packet: interrupt after 1 packet. */
#define COALESCE_COUNT     1
```

### Cambio 5 — Prototipo de `dump_rx_bds()`

Agrega este prototipo debajo de `static void rx_isr(void *callback);`:

```c
static void rx_isr(void *callback);
static void dump_rx_bds(void);
```

### Cambio 6 — Variable `w` en `setup_rx()`

En `setup_rx()`, debajo de la declaración `int i;`, agrega `int w;`:

```c
    int n_bds;
    int status;
    int i;
    int w;

    /* Polling mode: no interrupts */
```

### Cambio 7 — Limpiar los buffers RX uno por uno

En `setup_rx()`, reemplaza el bucle que pone `rx[i] = 0` y el `Xil_DCacheFlushRange` que le sigue por:

```c
    for (i = 0; i < NUM_PKTS; i++) {
        rx = (u32 *)(RX_BUFFER_BASE + i * BUF_STRIDE);
        for (w = 0; w < PKT_WORDS; w++) {
            rx[w] = 0;
        }
        Xil_DCacheFlushRange((UINTPTR)rx, PKT_BYTES);
    }
```

### Cambio 8 — Saltar al siguiente buffer

En `setup_rx()` **y** en `setup_tx_and_send()`, cambia `buf += PKT_BYTES;` por:

```c
        buf += BUF_STRIDE;
```

### Cambio 9 — Llenar los buffers TX uno por uno

En `setup_tx_and_send()`, reemplaza el doble bucle del patrón y el `Xil_DCacheFlushRange` que le sigue por:

```c
    for (p = 0; p < NUM_PKTS; p++) {
        tx = (u32 *)(TX_BUFFER_BASE + p * BUF_STRIDE);
        for (w = 0; w < PKT_WORDS; w++) {
            tx[w] = ((u32)p << 16) | (u32)w;
        }
        /* The DMA reads DDR, not the CPU cache: push each segment */
        Xil_DCacheFlushRange((UINTPTR)tx, PKT_BYTES);
    }
```

### Cambio 10 — SOF solo en el primero, EOF solo en el último

En `setup_tx_and_send()`, reemplaza la llamada `XAxiDma_BdSetCtrl(bd, XAXIDMA_BD_CTRL_TXSOF_MASK | XAXIDMA_BD_CTRL_TXEOF_MASK);` (con su comentario) por esto, **fuera** del `if` de error que está justo arriba (después de su `}`). **Este es el cambio clave de la etapa**: ahora los 8 descriptores forman un solo paquete AXI-Stream, y `TLAST` sale solo al final del último.

```c
        /* Stage 3: ONE packet over all descriptors:
           SOF only on the first one, EOF only on the last one */
        u32 ctrl = 0;
        if (p == 0) {
            ctrl |= XAXIDMA_BD_CTRL_TXSOF_MASK;
        }
        if (p == NUM_PKTS - 1) {
            ctrl |= XAXIDMA_BD_CTRL_TXEOF_MASK;
        }
        XAxiDma_BdSetCtrl(bd, ctrl);
```

### Cambio 11 — Mostrar los descriptores RX

En `main()`, justo después de la línea que imprime `"RX: %d descriptors, %d interrupts"`, agrega:

```c
    xil_printf("RX: %d descriptors, %d interrupts\r\n", rx_done, rx_irqs);
    dump_rx_bds();

```

### Cambio 12 — Nueva `check_data()`

Reemplaza la función `check_data()` completa (con su comentario) por esta, que compara segmento por segmento:

```c
/* ---------------------------------------------------------------------- */
/* Compare RX against TX, segment by segment                              */
/* ---------------------------------------------------------------------- */
static int check_data(void)
{
    int errors = 0;
    int p;
    int w;

    for (p = 0; p < NUM_PKTS; p++) {
        u32 *tx = (u32 *)(TX_BUFFER_BASE + p * BUF_STRIDE);
        u32 *rx = (u32 *)(RX_BUFFER_BASE + p * BUF_STRIDE);

        /* The DMA wrote DDR behind the CPU's back: discard stale lines */
        Xil_DCacheInvalidateRange((UINTPTR)rx, PKT_BYTES);

        for (w = 0; w < PKT_WORDS; w++) {
            if (rx[w] != tx[w]) {
                if (errors < 10) {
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
```

### Cambio 13 — Función `dump_rx_bds()`

Pega esto al **final** del archivo. Lee la palabra STATUS de cada descriptor RX directamente de memoria (offset `0x1C`), sin la máscara del driver, así que aquí **sí** se ve la longitud:

```c
/* ---------------------------------------------------------------------- */
/* Stage 3: read the RX descriptors straight from DDR                     */
/* ---------------------------------------------------------------------- */
static void dump_rx_bds(void)
{
    int i;

    /* The DMA wrote the STATUS words: invalidate before reading them */
    Xil_DCacheInvalidateRange(RX_BD_SPACE_BASE,
                              NUM_PKTS * XAXIDMA_BD_MINIMUM_ALIGNMENT);

    for (i = 0; i < NUM_PKTS; i++) {
        UINTPTR bd = RX_BD_SPACE_BASE + i * XAXIDMA_BD_MINIMUM_ALIGNMENT;
        u32 sts = Xil_In32(bd + XAXIDMA_BD_STS_OFFSET);

        xil_printf("RX BD %d @0x%08x: STATUS 0x%08x  SOF=%d EOF=%d  %d bytes\r\n",
                   i, (u32)bd, sts,
                   (sts & XAXIDMA_BD_STS_RXSOF_MASK) ? 1 : 0,
                   (sts & XAXIDMA_BD_STS_RXEOF_MASK) ? 1 : 0,
                   (int)(sts & 0x007FFFFF));
    }
}
```

### Qué esperar

```
=== AXI DMA SG: one packet over 8 descriptors ===
GIC: TX IRQ 61, RX IRQ 62, coalescing 1
RX ring: 1024 descriptors available, 8 armed
TX ring: 8 descriptors sent
TX: 8 descriptors, 1 interrupts
RX: 8 descriptors, 1 interrupts
RX BD 0 @0x10010000: STATUS 0x88000400  SOF=1 EOF=0  1024 bytes
RX BD 1 @0x10010040: STATUS 0x80000400  SOF=0 EOF=0  1024 bytes
...
RX BD 7 @0x100101C0: STATUS 0x84000400  SOF=0 EOF=1  1024 bytes
check_data: 0 errors
PASS: 8 packets of 1024 bytes received correctly
```

- `TX: 8 descriptors, 1 interrupts`: una sola interrupción por canal, porque hay **un**
  paquete y el umbral de coalescing es 1 paquete. Al llegar, el *handler* recoge los 8
  descriptores de una vez.
- `0x88000400` = Cmplt + **RXSOF** + 1024 bytes: aquí empieza el paquete.
- `0x80000400` = Cmplt + 1024 bytes: descriptores del medio, sin SOF ni EOF.
- `0x84000400` = Cmplt + **RXEOF** + 1024 bytes: aquí llegó `TLAST`, fin del paquete.
- Los descriptores están a `0x40` bytes uno del otro: la alineación de 64 bytes del anillo.

Compáralo con la etapa 1, donde cada descriptor RX tenía SOF y EOF (`0x8C000000`) porque cada
descriptor era un paquete completo.

<details>
<summary>Archivo <code>main.c</code> completo de la etapa 3 (para comparar con el tuyo)</summary>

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
#include "xscugic.h"
#include "xil_exception.h"
#include "xil_io.h"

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

/* Stage 3: buffers are NOT contiguous: one segment every 64 KB */
#define BUF_STRIDE         0x00010000U

#define POLL_TIMEOUT       10000000U

static XAxiDma AxiDma;

static int setup_rx(XAxiDma *dma);
static int setup_tx_and_send(XAxiDma *dma);
static int check_data(void);

/* ---------------------------------------------------------------------- */
/* Stage 2: interrupts                                                    */
/* ---------------------------------------------------------------------- */
#define INTC_DEVICE_ID     XPAR_SCUGIC_SINGLE_DEVICE_ID
#define TX_INTR_ID         XPAR_FABRIC_AXIDMA_0_MM2S_INTROUT_VEC_ID  /* 61 */
#define RX_INTR_ID         XPAR_FABRIC_AXIDMA_0_S2MM_INTROUT_VEC_ID  /* 62 */

/* Interrupt coalescing counts PACKETS (descriptors with EOF), not
   descriptors. Stage 3 sends ONE packet: interrupt after 1 packet. */
#define COALESCE_COUNT     1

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

    /* 2. Interrupt controller BEFORE starting the DMA */
    status = setup_intr(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_intr failed\r\n");
        return XST_FAILURE;
    }

    /* 3. RX first, then TX (same as stage 1) */
    status = setup_rx(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_rx failed\r\n");
        return XST_FAILURE;
    }
    status = setup_tx_and_send(&AxiDma);
    if (status != XST_SUCCESS) {
        xil_printf("ERROR: setup_tx_and_send failed\r\n");
        return XST_FAILURE;
    }

    /* 4. The CPU is free now: the ISRs count the completed descriptors */
    while ((tx_done < NUM_PKTS || rx_done < NUM_PKTS) && !dma_error) {
        if (--timeout == 0) {
            xil_printf("TIMEOUT: TX %d/%d, RX %d/%d\r\n",
                       tx_done, NUM_PKTS, rx_done, NUM_PKTS);
            return XST_FAILURE;
        }
    }
    if (dma_error) {
        xil_printf("ERROR: the DMA reported an error\r\n");
        return XST_FAILURE;
    }

    xil_printf("TX: %d descriptors, %d interrupts\r\n", tx_done, tx_irqs);
    xil_printf("RX: %d descriptors, %d interrupts\r\n", rx_done, rx_irqs);
    dump_rx_bds();

    /* 5. Compare received data with sent data */
    if (check_data() != XST_SUCCESS) {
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
    for (i = 0; i < NUM_PKTS; i++) {
        rx = (u32 *)(RX_BUFFER_BASE + i * BUF_STRIDE);
        for (w = 0; w < PKT_WORDS; w++) {
            rx[w] = 0;
        }
        Xil_DCacheFlushRange((UINTPTR)rx, PKT_BYTES);
    }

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

        buf += BUF_STRIDE;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    /* Hand the descriptors to the HW (flushes them from cache) ... */
    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS) {
        xil_printf("RX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* ... and start: writes CURDESC, DMACR.RS=1 and TAILDESC */
    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS) {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);
    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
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
        tx = (u32 *)(TX_BUFFER_BASE + p * BUF_STRIDE);
        for (w = 0; w < PKT_WORDS; w++) {
            tx[w] = ((u32)p << 16) | (u32)w;
        }
        /* The DMA reads DDR, not the CPU cache: push each segment */
        Xil_DCacheFlushRange((UINTPTR)tx, PKT_BYTES);
    }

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
        /* Stage 3: ONE packet over all descriptors:
           SOF only on the first one, EOF only on the last one */
        u32 ctrl = 0;
        if (p == 0) {
            ctrl |= XAXIDMA_BD_CTRL_TXSOF_MASK;
        }
        if (p == NUM_PKTS - 1) {
            ctrl |= XAXIDMA_BD_CTRL_TXEOF_MASK;
        }
        XAxiDma_BdSetCtrl(bd, ctrl);
        XAxiDma_BdSetId(bd, buf);

        buf += BUF_STRIDE;
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }

    status = XAxiDma_BdRingToHw(ring, NUM_PKTS, bd_first);
    if (status != XST_SUCCESS) {
        xil_printf("TX BdRingToHw failed (%d)\r\n", status);
        return XST_FAILURE;
    }

    /* Stage 2: enable interrupts with coalescing, before starting */
    status = XAxiDma_BdRingSetCoalesce(ring, COALESCE_COUNT, 0);
    if (status != XST_SUCCESS) {
        xil_printf("SetCoalesce failed (%d)\r\n", status);
        return XST_FAILURE;
    }
    XAxiDma_BdRingIntEnable(ring, XAXIDMA_IRQ_ALL_MASK);
    status = XAxiDma_BdRingStart(ring);
    if (status != XST_SUCCESS) {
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

    for (p = 0; p < NUM_PKTS; p++) {
        u32 *tx = (u32 *)(TX_BUFFER_BASE + p * BUF_STRIDE);
        u32 *rx = (u32 *)(RX_BUFFER_BASE + p * BUF_STRIDE);

        /* The DMA wrote DDR behind the CPU's back: discard stale lines */
        Xil_DCacheInvalidateRange((UINTPTR)rx, PKT_BYTES);

        for (w = 0; w < PKT_WORDS; w++) {
            if (rx[w] != tx[w]) {
                if (errors < 10) {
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

    if (irq & XAXIDMA_IRQ_ERROR_MASK) {
        dma_error = 1;
        return;
    }
    if (!(irq & (XAXIDMA_IRQ_IOC_MASK | XAXIDMA_IRQ_DELAY_MASK))) {
        return;
    }

    /* Same as stage 1 polling, but only when the HW tells us to */
    n = XAxiDma_BdRingFromHw(ring, XAXIDMA_ALL_BDS, &bd_first);
    bd = bd_first;
    for (i = 0; i < n; i++) {
        u32 sts = XAxiDma_BdGetSts(bd);
        if ((sts & XAXIDMA_BD_STS_ALL_ERR_MASK) ||
            !(sts & XAXIDMA_BD_STS_COMPLETE_MASK)) {
            dma_error = 1;
        }
        bd = (XAxiDma_Bd *)XAxiDma_BdRingNext(ring, bd);
    }
    if (n > 0) {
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
    if (cfg == NULL) {
        return XST_FAILURE;
    }
    status = XScuGic_CfgInitialize(&Intc, cfg, cfg->CpuBaseAddress);
    if (status != XST_SUCCESS) {
        return XST_FAILURE;
    }

    /* Priority 0xA0, rising-edge trigger (0x3) */
    XScuGic_SetPriorityTriggerType(&Intc, TX_INTR_ID, 0xA0, 0x3);
    XScuGic_SetPriorityTriggerType(&Intc, RX_INTR_ID, 0xA0, 0x3);

    /* The ring pointer is passed to the ISR as 'callback' */
    status = XScuGic_Connect(&Intc, TX_INTR_ID, (Xil_InterruptHandler)tx_isr,
                             XAxiDma_GetTxRing(dma));
    if (status != XST_SUCCESS) {
        return XST_FAILURE;
    }
    status = XScuGic_Connect(&Intc, RX_INTR_ID, (Xil_InterruptHandler)rx_isr,
                             XAxiDma_GetRxRing(dma));
    if (status != XST_SUCCESS) {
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

    for (i = 0; i < NUM_PKTS; i++) {
        UINTPTR bd = RX_BD_SPACE_BASE + i * XAXIDMA_BD_MINIMUM_ALIGNMENT;
        u32 sts = Xil_In32(bd + XAXIDMA_BD_STS_OFFSET);

        xil_printf("RX BD %d @0x%08x: STATUS 0x%08x  SOF=%d EOF=%d  %d bytes\r\n",
                   i, (u32)bd, sts,
                   (sts & XAXIDMA_BD_STS_RXSOF_MASK) ? 1 : 0,
                   (sts & XAXIDMA_BD_STS_RXEOF_MASK) ? 1 : 0,
                   (int)(sts & 0x007FFFFF));
    }
}
```

</details>

## Checklist

- [x] Etapa 1: 8/8 paquetes correctos por polling.
- [x] Etapa 2: mismas pruebas con interrupciones; coalescing medido.
- [ ] Etapa 3: un paquete en varios BDs, SOF/EOF verificados en RX.

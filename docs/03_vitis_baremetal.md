# 3. Aplicación bare-metal en Vitis: Scatter-Gather paso a paso

El código lo escribes tú en `Vitis/dma_sg_app/src/`. Aquí está el plan, la API del driver y
las trampas típicas. Avanza por etapas y revisemos cada una antes de seguir.

## 3.0 Preparar el workspace

Sigue [Vitis/README.md](../Vitis/README.md): `xsct platform.tcl` y `xsct app.tcl`.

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

Pregunta: ¿qué alineación necesitan los BDs? (Pista: `XAXIDMA_BD_MINIMUM_ALIGNMENT`, y la
tabla del descriptor en [00_teoria_sg.md](00_teoria_sg.md)).

## 3.2 La API del driver `xaxidma` (modo SG)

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

Objetivo: enviar **N = 8 paquetes de 1 KB**, uno por BD, y recibirlos en 8 buffers RX.

Esqueleto (complétalo tú):

```c
int main(void)
{
    // 1. Inicializar el DMA y comprobar que tiene SG.
    // 2. Deshabilitar interrupciones de ambos anillos (XAxiDma_BdRingIntDisable)
    //    porque esta etapa es por polling.
    // 3. Crear anillo RX en 0x10010000, clonar plantilla, reservar N BDs,
    //    apuntar cada uno a su buffer RX, BdRingToHw y BdRingStart.
    //    -> RX va PRIMERO: debe estar listo antes de que salgan datos.
    // 4. Llenar los buffers TX con un patrón (p. ej. paquete i, palabra j: (i<<16)|j).
    // 5. Flush de caché de buffers TX (y de los BDs, si los tocas a mano).
    // 6. Crear anillo TX en 0x10000000, reservar N BDs, cada uno con
    //    SOF|EOF (1 paquete = 1 BD), BdRingToHw y BdRingStart.
    // 7. Esperar: sumar lo que devuelve XAxiDma_BdRingFromHw en TX y en RX hasta N.
    // 8. Invalidar caché de buffers RX y comparar con TX.
    // 9. Imprimir resultado y liberar BDs (BdRingFree).
}
```

Preguntas para ti antes de probar:

1. ¿Por qué hay que hacer *flush* de los buffers TX pero *invalidate* de los RX?
2. ¿Qué pasa si arrancas TX antes que RX y la FIFO de 1024 palabras se llena?
3. ¿Qué valor esperas leer en `XAxiDma_BdGetActualLength` de cada BD RX?

## 3.4 Etapa 2 — Interrupciones

- Configura el GIC (`XScuGic`) y conecta los handlers a los IDs 61 (TX) y 62 (RX).
- Habilita `XAXIDMA_IRQ_IOC_MASK | XAXIDMA_IRQ_ERROR_MASK` en los anillos.
- Prueba el **coalescing**: `XAxiDma_BdRingSetCoalesce(ring, 8, 0)` → una sola interrupción
  después de 8 BDs. Cuenta cuántas interrupciones llegan con y sin coalescing.

## 3.5 Etapa 3 — Scatter de verdad

Envía **un solo paquete** repartido en 4 BDs con buffers **no contiguos**: el primero con SOF,
el último con EOF, los del medio sin ninguno. En RX, observa cómo los bits RXSOF/RXEOF del
`Status` te dicen dónde empieza y termina el paquete recibido.

## Checklist

- [ ] Etapa 1: 8/8 paquetes correctos por polling.
- [ ] Etapa 2: mismas pruebas con interrupciones; coalescing medido.
- [ ] Etapa 3: un paquete en varios BDs, SOF/EOF verificados en RX.

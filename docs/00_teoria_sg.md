# 0. Teoría: AXI DMA en modo Scatter-Gather

Referencia oficial: **PG021 – AXI DMA v7.1 LogiCORE IP Product Guide**. Tenla abierta; aquí
resumimos lo que necesitas para este proyecto.

## Modo simple vs. Scatter-Gather

**Modo simple (Direct Register Mode):** el CPU escribe dirección origen y longitud en registros
del DMA. Una transferencia = un buffer contiguo. Para mover el siguiente buffer el CPU tiene que
esperar la interrupción y volver a programar. El CPU está "en el lazo" en cada transferencia.

**Modo Scatter-Gather:** el CPU construye en memoria (DDR) una **lista enlazada de descriptores**.
Cada descriptor dice "mueve N bytes desde/hacia la dirección X" y apunta al siguiente descriptor.
El DMA tiene un tercer maestro AXI (`M_AXI_SG`) con el que **lee los descriptores él mismo**,
ejecuta las transferencias una tras otra y **escribe de vuelta el estado** en cada descriptor.
El CPU solo arranca la cadena y luego recoge resultados.

Ventajas:
- Buffers **no contiguos** en memoria ("scatter" al escribir, "gather" al leer).
- Un paquete AXI-Stream puede repartirse en varios descriptores (SOF … EOF).
- Menos interrupciones (se pueden agrupar con *IRQ coalescing*).
- Modo cíclico: el anillo de descriptores se recorre indefinidamente (útil para streaming continuo).

## Arquitectura del IP

```
                 ┌───────────── AXI DMA ─────────────┐
 PS (GP0) ──────►│ S_AXI_LITE  (registros de control)│
                 │                                    │
 DDR (HP0) ◄────►│ M_AXI_SG    (lee/escribe descriptores)
 DDR (HP0) ◄─────│ M_AXI_MM2S  (lee datos de memoria) │──► M_AXIS_MM2S  (stream de salida)
 DDR (HP0) ─────►│ M_AXI_S2MM  (escribe datos)        │◄── S_AXIS_S2MM  (stream de entrada)
                 │ mm2s_introut / s2mm_introut ──► IRQ │
                 └────────────────────────────────────┘
```

- **MM2S** (Memory-Map to Stream): DDR → stream (TX desde el punto de vista del PS).
- **S2MM** (Stream to Memory-Map): stream → DDR (RX).

Cada canal tiene **su propia cadena de descriptores**.

## El descriptor (sin multicanal, direcciones de 32 bits)

Cada descriptor ocupa 13 palabras de 32 bits y debe estar **alineado a 16 palabras (0x40 bytes)**.

| Offset | Nombre | Contenido |
|---|---|---|
| 0x00 | NXTDESC | Dirección del siguiente descriptor (alineada a 0x40) |
| 0x04 | NXTDESC_MSB | Parte alta (solo si address width > 32) |
| 0x08 | BUFFER_ADDRESS | Dirección del buffer de datos |
| 0x0C | BUFFER_ADDRESS_MSB | Parte alta |
| 0x10–0x14 | Reservado | |
| 0x18 | CONTROL | `[25:0]` longitud en bytes · bit 27 **TXSOF** · bit 26 **TXEOF** (solo MM2S) |
| 0x1C | STATUS | bit 31 **Cmplt** · bits 30..28 errores (DMADecErr, DMASlvErr, DMAIntErr) · `[25:0]` bytes transferidos · en S2MM: bits 27/26 RXSOF/RXEOF |
| 0x20–0x30 | APP0–APP4 | Campos de usuario (solo con *Status/Control stream*) |

> La longitud máxima por descriptor la define el parámetro **Width of Buffer Length Register**
> (por ejemplo 23 bits → hasta 8 MB − 1).

## Registros clave (offset desde la base del DMA)

| Canal | DMACR (control) | DMASR (estado) | CURDESC | TAILDESC |
|---|---|---|---|---|
| MM2S | 0x00 | 0x04 | 0x08 | 0x10 |
| S2MM | 0x30 | 0x34 | 0x38 | 0x40 |

Bits importantes de **DMACR**: bit 0 `RS` (Run/Stop), bit 2 `Reset`, bit 4 `Cyclic BD Enable`,
bit 12 `IOC_IrqEn`, bit 13 `Dly_IrqEn`, bit 14 `Err_IrqEn`, `[23:16]` `IRQThreshold`.

> **IRQThreshold cuenta paquetes, no descriptores.** En modo SG el evento IOC solo ocurre al
> completar un descriptor con **EOF** (fin de paquete). Con `IRQThreshold = N` la interrupción
> llega después de N paquetes. Si un paquete ocupa varios descriptores y el umbral es mayor que
> el número de paquetes enviados, la interrupción no llega nunca (a menos que se use el
> *delay timer*).

Bits de **DMASR**: bit 0 `Halted`, bit 1 `Idle`, bit 3 `SGIncld`, bit 12 `IOC_Irq`, bit 14 `Err_Irq`.

## Secuencia de arranque (por canal)

1. Construir la cadena de descriptores en memoria (el último apunta al primero si es un anillo).
2. **Flush de caché** de descriptores y buffers TX (el DMA lee la DDR, no la caché del ARM).
3. Escribir **CURDESC** con la dirección del primer descriptor.
4. Escribir **DMACR**: `RS=1` + habilitación de interrupciones.
5. Escribir **TAILDESC** con la dirección del último descriptor → **esto arranca el DMA**.
6. El DMA procesa hasta llegar a TAILDESC, marca `Cmplt` en cada descriptor y queda *Idle*.
7. Para RX: **invalidar caché** de los buffers antes de leerlos desde el CPU.

> Orden importante: siempre arranca **S2MM antes que MM2S**, para que el receptor esté listo
> cuando los datos salgan del loopback.

## Nuestro diseño de prueba

Iteración 1: **loopback**. `M_AXIS_MM2S → AXI4-Stream Data FIFO → S_AXIS_S2MM`.
Enviamos N buffers dispersos en DDR con una cadena MM2S y los recibimos en otros N buffers con
una cadena S2MM; luego comparamos. Más adelante podemos meter un procesamiento en medio del stream.

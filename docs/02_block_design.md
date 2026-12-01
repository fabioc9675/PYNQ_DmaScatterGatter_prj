# 2. Block design: DMA Scatter-Gather en loopback

Esta parte **la haces tú** en la GUI. Aquí está el *qué* y el *por qué* de cada paso;
cuando termines un paso, revísalo conmigo antes de seguir.

Objetivo:

```
             M_AXI_GP0                          S_AXI_HP0
 ZYNQ7 PS ───────────► AXI Interconnect ─► DMA.S_AXI_LITE
    ▲                                     DMA.M_AXI_SG   ─┐
    │ IRQ_F2P ◄─ Concat ◄─ mm2s/s2mm_introut               ├─► SmartConnect ─► PS.S_AXI_HP0 ─► DDR
    │                                     DMA.M_AXI_MM2S ─┤
    │                                     DMA.M_AXI_S2MM ─┘
    │
    └ FCLK_CLK0 (100 MHz) para todo      DMA.M_AXIS_MM2S ─► AXIS Data FIFO ─► DMA.S_AXIS_S2MM
```

## Paso 0 – Abrir el proyecto

Abre `Projects/dma_sg/dma_sg.xpr` con Vivado 2022.2 (ver
[01_entorno_hog.md, sección 1.3](01_entorno_hog.md)).

## Paso 1 – Crear el block design en la carpeta correcta ⚠️

*Flow Navigator → IP INTEGRATOR → Create Block Design*

- **Design name:** `dma_sg_bd`
- **Directory:** cámbialo de `<Local to Project>` a la carpeta **`BD`** del repo
  (`C:/GitHub/PYNQ_DmaScatterGatter_prj/BD`).

Así el archivo queda en `BD/dma_sg_bd/dma_sg_bd.bd`, fuera de `Projects/`, y Hog lo puede versionar.

## Paso 2 – Zynq7 Processing System

1. Añade **ZYNQ7 Processing System**.
2. *Run Block Automation* → con board files: deja marcado *Apply Board Preset*.
3. Doble clic en el PS y configura:
   - *PS-PL Configuration → HP Slave AXI Interface* → habilita **S AXI HP0** (data width 64).
     *¿Por qué HP y no GP?* Los puertos HP van directo al controlador de DDR con FIFOs y ancho de
     banda alto: es la ruta para que un maestro del PL (el DMA) acceda a memoria.
   - *GP Master AXI Interface* → **M AXI GP0** habilitado (lo trae por defecto). Es la ruta del
     CPU hacia los registros del DMA.
   - *Clock Configuration → PL Fabric Clocks* → **FCLK_CLK0 = 100 MHz**.
   - *Interrupts* → habilita **Fabric Interrupts → PL-PS Interrupt Ports → IRQ_F2P[15:0]**.

## Paso 3 – AXI DMA

Añade **AXI Direct Memory Access** y configúralo:

| Opción | Valor | Por qué |
|---|---|---|
| Enable Scatter Gather Engine | ✅ **marcado** | ¡El objetivo del proyecto! Aparece el puerto `M_AXI_SG` |
| Enable Micro DMA | ❌ | |
| Enable Multi Channel Support | ❌ | Lo dejamos para una iteración futura |
| Enable Control / Status Stream | ❌ | Solo se usa con APP0–APP4 (p. ej. Ethernet) |
| Width of Buffer Length Register | **23** | Hasta 8 MB por descriptor |
| Address Width | **32** | Zynq-7000 tiene espacio de 32 bits |
| Enable Read Channel (MM2S) | ✅ · Memory Map Data Width 32 · Stream Data Width 32 · Max Burst 16 | |
| Enable Write Channel (S2MM) | ✅ · mismos valores | |
| Allow Unaligned Transfers (DRE) | ❌ | Obliga a alinear buffers; más simple en HW |

## Paso 4 – Loopback

Añade **AXI4-Stream Data FIFO** (FIFO depth 512 o 1024).

Conecta `DMA.M_AXIS_MM2S → FIFO.S_AXIS` y `FIFO.M_AXIS → DMA.S_AXIS_S2MM`.

Pregunta para ti: ¿por qué es importante que la FIFO propague `TLAST`? (Pista: mira cómo sabe
S2MM cuándo termina un paquete y qué pasa con los bits RXSOF/RXEOF del descriptor).

## Paso 5 – Conexiones AXI

Puedes usar *Run Connection Automation*, pero **revisa** lo que hace:

- `DMA.S_AXI_LITE` → maestro `PS.M_AXI_GP0` (crea AXI Interconnect + Processor System Reset).
- `DMA.M_AXI_SG`, `DMA.M_AXI_MM2S`, `DMA.M_AXI_S2MM` → esclavo `PS.S_AXI_HP0`.
  Asegúrate de que los **tres** terminan en el mismo SmartConnect/Interconnect hacia HP0.
  Si dejas `M_AXI_SG` sin conectar, el DMA no podrá leer descriptores y se quedará colgado.
- Todos los relojes (`s_axi_lite_aclk`, `m_axi_sg_aclk`, `m_axi_mm2s_aclk`, `m_axi_s2mm_aclk`,
  FIFO, interconnects, `S_AXI_HP0_ACLK`, `M_AXI_GP0_ACLK`) a **FCLK_CLK0**.
- Resets desde el *Processor System Reset* (`peripheral_aresetn` / `interconnect_aresetn`).

## Paso 6 – Interrupciones

Añade **Concat** con 2 entradas: `In0 ← mm2s_introut`, `In1 ← s2mm_introut`, `dout → PS.IRQ_F2P`.

En Zynq-7000, IRQ_F2P[0] es el ID **61** y IRQ_F2P[1] el **62** en el GIC (lo usaremos en Vitis).

## Paso 7 – Address Editor

Revisa la pestaña *Address Editor*:

- `axi_dma_0/S_AXI_LITE` visto desde el PS → típico `0x4040_0000`, rango 64K.
- Para **cada** maestro del DMA (`Data_SG`, `Data_MM2S`, `Data_S2MM`) debe aparecer
  `processing_system7_0/S_AXI_HP0/HP0_DDR_LOWOCM` en `0x0000_0000`, rango 512M.

Si algún segmento aparece *Excluded* o *Unassigned*, asígnalo.

## Paso 8 – Validar y guardar

- *Validate Design* (F6) → sin errores críticos.
- Guarda el BD.

## Paso 9 – Top del proyecto y registro en Hog

1. El `.bd` ya está fuera de `Projects/` (paso 1), así que Hog lo puede listar.
2. El top del proyecto es el **wrapper VHDL** del BD, versionado en su lugar de origen:
   - *Clic derecho sobre el BD → Create HDL Wrapper → "Let Vivado manage wrapper..."*.
     Vivado lo genera en `BD/dma_sg_bd/hdl/dma_sg_bd_wrapper.vhd`.
   - En `.gitignore` se ignora todo lo generado del BD **excepto** el `.bd` y ese wrapper
     (ojo: los patrones deben escribir `BD/` en mayúscula; en Linux git distingue mayúsculas).
3. Marca el wrapper como top en Vivado y usa los **botones de Hog** de la barra de herramientas
   para regenerar las listas y el `hog.conf` a partir del proyecto abierto. Hog crea:

   ```
   Top/dma_sg/list/ips.src             BD/dma_sg_bd/dma_sg_bd.bd
   Top/dma_sg/list/xil_defaultlib.src  BD/dma_sg_bd/hdl/dma_sg_bd_wrapper.vhd top=dma_sg_bd_wrapper 93
   ```

   El nombre del `.src` es la librería VHDL (`xil_defaultlib`); `93` es el estándar VHDL.
   Hog por defecto busca una entidad llamada `top_dma_sg`; la propiedad `top=` le dice que el
   top es otra entidad. Revisa siempre con `git diff` lo que Hog regeneró antes de hacer commit.
4. Si cambias los puertos externos del BD, regenera el wrapper y haz commit del archivo actualizado.
5. Commit antes de generar el bitstream (si no, Hog marca la versión como 0):

```bash
git add -A .gitignore BD Top
git commit -m "Add DMA SG loopback block design with VHDL wrapper as top"
```

## Paso 10 – Bitstream y XSA

Sigue la [sección 1.3 de 01_entorno_hog.md](01_entorno_hog.md): en la consola Tcl
`set env(PATH) "C:/Xilinx/Vivado/2022.2/bin;$env(PATH)"` y luego *Generate Bitstream*.

Hog exporta el XSA (fixed, con bitstream) a `bin/dma_sg-<versión>/` y el hook
`Top/dma_sg/post-bitstream.tcl` lo copia a **`Products/dma_sg_bd_wrapper.xsa`**. Ese `.xsa` es
la entrada para Vitis en el siguiente capítulo.

## Checklist antes de pasar a Vitis

- [ ] El SG está habilitado (existe `M_AXI_SG`).
- [ ] Los tres maestros del DMA ven la DDR en el Address Editor.
- [ ] Las dos interrupciones llegan a `IRQ_F2P`.
- [ ] Las listas y el `hog.conf` regenerados con los botones de Hog están en un commit.
- [ ] `Products/dma_sg_bd_wrapper.xsa` existe y viene de un build limpio (`Products/xsa_version.txt`).
- [ ] Bitstream generado sin violaciones de timing.

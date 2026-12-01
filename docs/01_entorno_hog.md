# 1. Entorno y flujo de trabajo con Hog

## 1.1 Board files de la PYNQ-Z2 (recomendado)

Tu Vivado 2022.2 trae los board files de la PYNQ-Z1 pero **no** los de la PYNQ-Z2. Con ellos el
bloque ZYNQ7 PS se configura (DDR, MIO, relojes) con *Run Block Automation → Apply Board Preset*.
Si no, tendrías que configurar a mano la DDR3 (MT41K256M16 RE-125) y los MIO.

Opción A – desde Vivado: *Tools → Vivado Store → Boards* → busca **pynq-z2** → *Install*.

Opción B – manual: descarga los board files de TUL (`pynq-z2.zip`) y descomprímelos en
`C:\Xilinx\Vivado\2022.2\data\boards\board_files\` (debe quedar `...\board_files\pynq-z2\A.0\board.xml`).

Verifica en la consola Tcl de Vivado:

```tcl
get_board_parts *pynq-z2*
```

Luego **descomenta** la línea `BOARD_PART` en [Top/dma_sg/hog.conf](../Top/dma_sg/hog.conf),
usando exactamente el nombre que devolvió el comando anterior.

## 1.2 Cómo piensa Hog

- El proyecto `.xpr` **no se versiona**. Lo que se versiona es la *receta*:
  - `Top/<proyecto>/hog.conf` → part, board, propiedades de runs.
  - `Top/<proyecto>/list/*.src` → qué archivos entran al proyecto.
  - Los propios fuentes: `BD/…/*.bd`, `src/*.vhd`, `.xci`, `.xdc`…
- `CREATE` regenera el proyecto desde cero en `Projects/<proyecto>/`.
- Hog embebe en el bitstream la versión (tag `vX.Y.Z`) y el hash de git: así cualquier
  bitstream es trazable al commit exacto que lo generó. Por eso Hog exige que exista al menos un
  tag `v0.0.0` y prefiere que el repo esté limpio (sin cambios sin commit) al sintetizar.
- El top por defecto se llama **`top_<proyecto>`** (`top_dma_sg`). Se puede cambiar en la lista
  con la propiedad `top=`; aquí usamos el wrapper VHDL del BD: `BD/dma_sg_bd/hdl/dma_sg_bd_wrapper.vhd top=dma_sg_bd_wrapper`.
- El lenguaje del proyecto es **VHDL** (`TARGET_LANGUAGE = VHDL` en `hog.conf`).

## 1.3 Comandos útiles (Windows)

Define un alias en PowerShell para no repetir la ruta:

```powershell
function hog { & C:\Xilinx\Vivado\2022.2\bin\vivado.bat -mode batch -notrace -nojournal -nolog -source Hog/Tcl/launch.tcl -tclargs @args }
```

| Acción | Comando |
|---|---|
| Crear / recrear proyecto | `hog CREATE dma_sg` |
| Síntesis + implementación + bitstream | `hog WORKFLOW dma_sg` |
| Solo síntesis | `hog SYNTH dma_sg` |
| Ver todas las opciones | `hog HELP` |

Los resultados (bit, xsa, reportes) quedan en `bin/` (ignorada por git).

También puedes abrir `Projects/dma_sg/dma_sg.xpr` en la GUI y trabajar normal: Hog instala hooks
que verifican, al sintetizar, que las listas coinciden con el proyecto.

## 1.4 Regla de oro

> Todo archivo nuevo que añadas al proyecto debe **vivir fuera de `Projects/`** y estar
> **listado en un `.src`**. Si no, la próxima vez que hagas `CREATE` desaparece.

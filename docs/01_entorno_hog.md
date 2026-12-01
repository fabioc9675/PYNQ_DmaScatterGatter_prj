# 1. Entorno y flujo de trabajo con Hog

## 1.1 Board files de la PYNQ-Z2 (recomendado)

Tu Vivado 2022.2 trae los board files de la PYNQ-Z1 pero **no** los de la PYNQ-Z2. Con ellos el
bloque ZYNQ7 PS se configura (DDR, MIO, relojes) con *Run Block Automation → Apply Board Preset*.
Si no, tendrías que configurar a mano la DDR3 (MT41K256M16 RE-125) y los MIO.

Opción A – desde Vivado: *Tools → Vivado Store → Boards* → busca **pynq-z2** → *Install*.
Los guarda en tu perfil (`%APPDATA%\Xilinx\Vivado\2022.2\xhub\...`).

> ⚠️ Los boards del Store **solo los carga la GUI**. Vivado en modo batch (Hog por comando) no
> los ve y falla con `Board 49-71 ... board_part definition was not found`. Si usas
> `set_param board.repoPaths` en un `Vivado_init.tcl`, la ruta queda guardada en el proyecto y
> Hog reporta un CRITICAL WARNING (`BOARD_PART_REPO_PATHS ... does not match hog.conf`) y pone
> la versión del firmware en 0. Para el flujo por comando usa la opción B.

Opción B – en la instalación de Vivado (**recomendada para el flujo por comando**): copia los
board files a `C:\Xilinx\Vivado\2022.2\data\boards\board_files\` de modo que quede
`...\board_files\pynq-z2\A.0\board.xml`. Si ya los instalaste desde el Store, cópialos de ahí
(Git Bash):

```bash
cp -r "$APPDATA/Xilinx/Vivado/2022.2/xhub/board_store/xilinx_board_store/XilinxBoardStore/Vivado/2022.2/boards/TUL/pynq-z2/A.0/1.0/." \
      /c/Xilinx/Vivado/2022.2/data/boards/board_files/pynq-z2/A.0/
```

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

## 1.3 Comandos (Git Bash)

Usa el script [run_hog.sh](../run_hog.sh) desde la raíz del repo. Pone Vivado/Vitis **2022.2**
primero en el `PATH` (importante: Hog lanza otras instancias de `vivado` para exportar el XSA, y
si el PATH apunta a otra versión, falla).

| Acción | Comando |
|---|---|
| Crear / recrear proyecto | `./run_hog.sh CREATE dma_sg` |
| Recrear + síntesis + implementación + bitstream + XSA | `./run_hog.sh WORKFLOW -recreate dma_sg` |
| Solo síntesis | `./run_hog.sh SYNTH dma_sg` |
| Ver todas las opciones | `./run_hog.sh HELP` |

> Sin `-recreate`, `WORKFLOW` abre el `.xpr` existente tal cual (no lo regenera desde las listas).

Resultados:

- `bin/dma_sg-<versión>/`: `.bit`, `.xsa`, reportes de timing y utilización (nombre trazable a git).
- `Products/dma_sg_bd_wrapper.xsa`: copia con nombre fijo para Vitis
  (la hace [Top/dma_sg/post-bitstream.tcl](../Top/dma_sg/post-bitstream.tcl)).

Ambas carpetas están ignoradas por git.

También puedes abrir `Projects/dma_sg/dma_sg.xpr` en la GUI y trabajar normal: Hog instala hooks
que verifican, al sintetizar, que las listas coinciden con el proyecto.

## 1.4 Regla de oro

> Todo archivo nuevo que añadas al proyecto debe **vivir fuera de `Projects/`** y estar
> **listado en un `.src`**. Si no, la próxima vez que hagas `CREATE` desaparece.

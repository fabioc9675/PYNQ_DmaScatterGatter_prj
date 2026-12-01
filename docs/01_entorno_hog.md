# 1. Entorno y flujo de trabajo con Hog

## 1.1 Board files de la PYNQ-Z2 (recomendado)

Tu Vivado 2022.2 trae los board files de la PYNQ-Z1 pero **no** los de la PYNQ-Z2. Con ellos el
bloque ZYNQ7 PS se configura (DDR, MIO, relojes) con *Run Block Automation → Apply Board Preset*.
Si no, tendrías que configurar a mano la DDR3 (MT41K256M16 RE-125) y los MIO.

Instálalos desde Vivado: *Tools → Vivado Store → Boards* → busca **pynq-z2** → *Install*.
Quedan en tu perfil (`%APPDATA%\Xilinx\Vivado\2022.2\xhub\...`), sin tocar la instalación.

> ⚠️ Los boards del Store **solo los carga la GUI**. Vivado en modo batch (Hog por línea de
> comandos) no los ve y falla con `Board 49-71 ... board_part definition was not found`.
> Por eso en este proyecto **trabajamos desde la GUI** (sección 1.3).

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

## 1.3 Flujo de trabajo (GUI de Vivado 2022.2)

1. Abre `Projects/dma_sg/dma_sg.xpr` con **Vivado 2022.2**.
2. Comprueba en *Settings → General* que *Project device* sea `pynq-z2`. Si no, en la consola Tcl:
   `set_property board_part tul.com.tw:pynq-z2:part0:1.0 [current_project]`
3. **Antes** de generar el bitstream, ejecuta en la consola Tcl (solo afecta a esa sesión):

   ```tcl
   set env(PATH) "C:/Xilinx/Vivado/2022.2/bin;$env(PATH)"
   ```

   ¿Por qué? Al terminar el bitstream, Hog exporta el XSA lanzando otro `vivado` que toma del
   `PATH`. En esta máquina el primero del PATH es el 2022.1, que no puede abrir un proyecto 2022.2.
4. *Generate Bitstream*. Los hooks de Hog se ejecutan solos y al final quedan:
   - `bin/dma_sg-<versión>/`: `.bit`, `.xsa`, reportes de timing y utilización (nombre trazable a git).
   - `Products/dma_sg_bd_wrapper.xsa`: copia con nombre fijo para Vitis
     (la hace [Top/dma_sg/post-bitstream.tcl](../Top/dma_sg/post-bitstream.tcl)).
5. Si el XSA no aparece en `Products/`, expórtalo a mano: *File → Export → Export Hardware →
   Include bitstream* → `Products/dma_sg_bd_wrapper.xsa`.

Ambas carpetas (`bin/`, `Products/`) están ignoradas por git.

Cuando cambies el BD o añadas fuentes, usa los **botones de Hog** de la barra de herramientas
para regenerar las listas y el `hog.conf`, revisa con `git diff` y haz commit **antes** de generar
el bitstream: si el repo no está limpio, Hog marca la versión como 0 (bitstream "dirty").

> No ejecutes `source Hog/Tcl/launch.tcl` desde la consola de la GUI: termina con `exit` y
> cierra Vivado.

## 1.4 Regla de oro

> Todo archivo nuevo que añadas al proyecto debe **vivir fuera de `Projects/`** y estar
> **listado en un `.src`**. Si no, la próxima vez que hagas `CREATE` desaparece.

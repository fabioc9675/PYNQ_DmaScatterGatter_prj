# PYNQ-Z2 · AXI DMA en modo Scatter-Gather

Proyecto de aprendizaje para entender y usar el **AXI DMA de Xilinx en modo Scatter-Gather (SG)**
sobre la placa **PYNQ-Z2** (Zynq-7020, `xc7z020clg400-1`).

- **Iteración 1:** aplicación bare-metal en **Vitis 2022.2** (sin PYNQ/Linux).
- **Iteración 2:** el mismo bitstream controlado desde **PYNQ** (Python, Jupyter).

El proyecto de Vivado se versiona con [Hog](https://hog.readthedocs.io) (CERN), incluido como submódulo.

## Requisitos

| Herramienta | Versión |
|---|---|
| Vivado / Vitis | 2022.2 |
| Git (con Git Bash en Windows) | ≥ 2.30 |
| Board files PYNQ-Z2 | `tul.com.tw:pynq-z2:part0:1.0` (opcional, recomendado) |

## Clonar

```bash
git clone --recursive <url-del-repo>
# si ya clonaste sin --recursive:
git submodule update --init
```

## Crear el proyecto de Vivado con Hog

Desde la raíz del repo, en **Git Bash** (Windows) o Linux:

```bash
./hog.sh CREATE dma_sg                 # crear / recrear el proyecto
./hog.sh WORKFLOW -recreate dma_sg     # recrear + bitstream + XSA
```

No modifica nada fuera del repo (ver [docs/01_entorno_hog.md](docs/01_entorno_hog.md)).
El XSA queda en `Products/dma_sg_bd_wrapper.xsa`.

El proyecto queda en `Projects/dma_sg/dma_sg.xpr` (carpeta ignorada por git: **nunca se versiona**;
se regenera siempre desde `Top/` y `BD/`).

## Estructura

```
Hog/                 Submódulo Hog (CERN), fijado a v10.58.0
Top/dma_sg/          Definición del proyecto para Hog
  hog.conf           Part, board, propiedades de síntesis/implementación
  list/*.src         Lista de fuentes que Hog añade al proyecto
  post-bitstream.tcl Copia el XSA a Products/
BD/                  Block design (.bd y wrapper VHDL versionados)
boards/              Board files PYNQ-Z2 (para no depender de la instalación)
tcl/vivado_init.tcl  Registra boards/ en el Vivado que lanza hog.sh
hog.sh               Ejecuta Hog con Vivado 2022.2 (Git Bash)
src/                 HDL propio (VHDL)
Vitis/               Workspace Vitis: platform.tcl, app.tcl, dma_sg_app/
docs/                Guía paso a paso
```

Carpetas generadas (ignoradas): `Projects/`, `bin/`, `Products/`, `Vitis/dma_sg_platform/`.

## Guía

1. [Teoría: ¿qué es Scatter-Gather?](docs/00_teoria_sg.md)
2. [Entorno y flujo con Hog](docs/01_entorno_hog.md)
3. [Block design (lo haces tú)](docs/02_block_design.md)
4. [Aplicación Vitis bare-metal](docs/03_vitis_baremetal.md) ([Vitis/README.md](Vitis/README.md))
5. Prueba con PYNQ — *próximamente*

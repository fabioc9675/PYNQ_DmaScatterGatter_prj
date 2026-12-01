#!/usr/bin/env bash
# Run Hog commands with Vivado 2022.2 from Git Bash (Windows) or Linux.
#
# Usage (from the repo root):
#   ./run_hog.sh CREATE dma_sg
#   ./run_hog.sh WORKFLOW -recreate dma_sg
#   ./run_hog.sh HELP
#
# Vivado 2022.2 is forced first in PATH because Hog launches extra "vivado"
# instances (e.g. to export the XSA) and must not pick another version.
# Override the install location with: XILINX_ROOT=/d/Xilinx ./run_hog.sh ...

set -euo pipefail

XILINX_ROOT="${XILINX_ROOT:-/c/Xilinx}"
VIVADO_VERSION="2022.2"
export PATH="$XILINX_ROOT/Vivado/$VIVADO_VERSION/bin:$XILINX_ROOT/Vitis/$VIVADO_VERSION/bin:$PATH"

cd "$(dirname "${BASH_SOURCE[0]}")"

if [[ "$(uname -s)" == MINGW* || "$(uname -s)" == MSYS* ]]; then
  VIVADO=vivado.bat
else
  VIVADO=vivado
fi

exec "$VIVADO" -mode batch -notrace -nojournal -nolog \
  -source Hog/Tcl/launch.tcl -tclargs "$@"

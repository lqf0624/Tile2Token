#!/usr/bin/env bash
# Run the same CPU checks in a standalone checkout or unpacked source tree.
set -euo pipefail
cd "$(dirname "$0")/../.."
export CUDA_VISIBLE_DEVICES="" OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1
build=$(mktemp -d)
trap 'rm -rf -- "$build"' EXIT
python3 -B -S tools/release/check_module_dependencies.py
python3 -B -S tools/release/check_public_inputs.py
cmake -S . -B "$build" -DBUILD_TESTING=ON -DTILESIM_BUILD_DEVELOPER_COMPONENTS=OFF
cmake --build "$build" --parallel 2
(cd "$build" && ctest --output-on-failure --no-tests=error)
python3 -B -S tools/release/check_installed_api.py --build "$build" \
  --expected tools/release/expected_cpu.json
python3 -B -S tools/validation/verify.py --cli "$build/TileSimCLI" --out "$build/verify"

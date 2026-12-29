#!/usr/bin/env bash
set -euo pipefail
mkdir -p /work/artifacts
nvidia-smi | tee /work/artifacts/nvidia-smi.txt
python3 - <<'PY' | tee /work/artifacts/runtime.json
import json
import torch
print(json.dumps({"torch": torch.__version__, "cuda_available": torch.cuda.is_available(), "device_count": torch.cuda.device_count()}, indent=2))
assert torch.cuda.is_available()
PY
echo "CUDA runtime check succeeded"

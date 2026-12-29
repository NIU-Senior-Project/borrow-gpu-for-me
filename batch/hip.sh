#!/usr/bin/env bash
set -euo pipefail
mkdir -p /work/artifacts
rocm-smi | tee /work/artifacts/rocm-smi.txt
python3 - <<'PY' | tee /work/artifacts/runtime.json
import json
import torch
print(json.dumps({"torch": torch.__version__, "rocm": getattr(torch.version, "hip", None), "cuda_available": torch.cuda.is_available(), "device_count": torch.cuda.device_count()}, indent=2))
assert torch.cuda.is_available()
PY
echo "ROCM runtime check succeeded"

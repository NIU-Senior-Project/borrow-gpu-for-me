#!/usr/bin/env bash
set -euo pipefail
# Supply /opt/mnist in the reviewed image and pin dependencies/image by digest.
cd /opt/mnist
mkdir -p /work/artifacts
rocm-smi | tee /work/artifacts/rocm-smi.txt
python3 -c 'import torch; assert torch.cuda.is_available(); print(torch.__version__)' | tee /work/artifacts/runtime.txt
python3 main.py 2>&1 | tee /work/artifacts/training.log

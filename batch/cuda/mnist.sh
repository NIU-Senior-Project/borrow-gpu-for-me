#!/usr/bin/env bash
set -euo pipefail
# Reproducible-image example: dependencies and source must already be baked into
# the digest-pinned image. No branch head or remote installer is fetched at runtime.
cd /opt/mnist
mkdir -p /work/artifacts
nvidia-smi | tee /work/artifacts/nvidia-smi.txt
python3 -c 'import torch; assert torch.cuda.is_available(); print(torch.__version__)' | tee /work/artifacts/runtime.txt
python3 main.py 2>&1 | tee /work/artifacts/training.log

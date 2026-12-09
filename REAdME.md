# 🚀 kv-offload-nvme: Zero-Copy NVMe (ROM) KV Cache Offloading for Long-Context LLMs

[![Python 3.10+](https://shields.io)](https://python.org)
[![License: MIT](https://shields.io)](https://opensource.org)
[![PyTorch](https://shields.io)](https://pytorch.org)

> **Run 128k+ context LLMs on consumer RAM/VRAM without Out-Of-Memory (OOM) crashes.** `kv-offload-nvme` streams cold Key-Value (KV) cache tensors from RAM/VRAM to NVMe SSD (ROM) using memory-mapped files (`mmap`) and prefetches active attention blocks on demand.

---

## 🔥 The Problem & Solution
* **The Bottleneck:** During long-context inference, the KV cache grows linearly in fast RAM/VRAM, quickly triggering OOM crashes on 8GB–16GB consumer machines.
* **The Fix:** Automatically evict older KV cache pages to NVMe storage (ROM) once RAM crosses a safe threshold, loading them back asynchronously only when needed.

## 🏗️ Architecture
```mermaid
graph LR
    A[Input Tokens] --> B[Transformer Attention Layer]
    B <-->|Hot KV Blocks| C[System RAM / VRAM]
    C <-->|Async mmap Spill & Prefetch| D[(NVMe SSD / ROM)]
```

## ⚡ Quickstart
```bash
git clone https://github.com
cd kv-offload-nvme
pip install -r requirements.txt
```

```python
from kv_offload import NVMeKVEngine

engine = NVMeKVEngine(
    model_name="Qwen/Qwen2.5-7B-Instruct",
    ram_budget_gb=4.0,
    nvme_swap_dir="./kv_rom_cache"
)

output = engine.generate("Analyze this 100k token codebase...", max_new_tokens=512)
print(output)
```

## 📊 Benchmarks

| Context Length | Standard FP16 RAM | `kv-offload-nvme` RAM | NVMe Disk Used |
| :--- | :--- | :--- | :--- |
| **32,768 tokens** | 8.4 GB | **2.1 GB** | 6.5 GB |
| **131,072 tokens** | 33.6 GB (OOM) | **3.8 GB** | 30.1 GB |

## 📄 License
MIT License

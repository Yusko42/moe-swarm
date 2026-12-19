import json
import math
import struct
from pathlib import Path

import gguf
import numpy as np

OUTPUT = Path(__file__).resolve().parent
ALIGNMENT = 32
TOKENS = ["<unk>", "hello", "world", "!"]
METADATA = {
    "general.architecture": "qwen3moe",
    "general.alignment": ALIGNMENT,
    "general.file_type": 12,
    "qwen3moe.embedding_length": 2048,
    "qwen3moe.attention.head_count": 32,
    "qwen3moe.attention.head_count_kv": 4,
    "qwen3moe.attention.key_length": 128,
    "qwen3moe.attention.value_length": 128,
    "qwen3moe.expert_count": 128,
    "qwen3moe.expert_used_count": 8,
    "qwen3moe.expert_feed_forward_length": 768,
    "tokenizer.ggml.tokens": TOKENS,
}

# GGUF dimensions, ne[0] first. Only the tensor shapes, vocabulary and
# number of layers are reduced. The attention and MoE metadata match §1.1.
LAYER_TENSORS = (
    ("blk.0.attn_q.weight", "Q4_K", (256, 1)),
    ("blk.0.attn_norm.weight", "F32", (8,)),
    ("blk.1.attn_q.weight", "Q3_K", (256, 2)),
    ("blk.1.attn_norm.weight", "F32", (8,)),
)
THIRD_LAYER = (
    ("blk.2.attn_q.weight", "Q3_K", (256, 1)),
    ("blk.2.attn_norm.weight", "F32", (8,)),
)
PINNED_TENSORS = (
    ("token_embd.weight", "Q3_K", (256, len(TOKENS))),
    ("output_norm.weight", "F32", (8,)),
)
# Elements per block and bytes per block, independent of the writer.
BLOCK_LAYOUT = {"F32": (1, 4), "Q3_K": (256, 110), "Q4_K": (256, 144)}


def write_expected(path, expected):
    path.with_suffix(".json").write_text(
        json.dumps(expected, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
        newline="\n",
    )


def write_valid(name, tensors):
    indices = {int(key.split(".")[1]) for key, _, _ in tensors if key.startswith("blk.")}
    if not indices or indices != set(range(len(indices))):
        raise ValueError("Block indices must start at zero and be contiguous")
    metadata = {**METADATA, "qwen3moe.block_count": len(indices)}
    path = OUTPUT / name
    writer = gguf.GGUFWriter(path, METADATA["general.architecture"])
    writer.add_custom_alignment(ALIGNMENT)
    writer.add_token_list(TOKENS)
    for key, value in metadata.items():
        if key.startswith("qwen3moe.") or key == "general.file_type":
            writer.add_uint32(key, value)

    layer_bytes = [0] * metadata["qwen3moe.block_count"]
    pinned_bytes = 0
    expected_tensors = []
    for tensor_name, kind, shape in tensors:
        block_elements, block_bytes = BLOCK_LAYOUT[kind]
        if shape[0] % block_elements:
            raise ValueError(f"{tensor_name}: incomplete {kind} block")
        row_bytes = shape[0] // block_elements * block_bytes
        size_bytes = row_bytes * math.prod(shape[1:])
        tensor_type = gguf.GGMLQuantizationType[kind]
        numpy_shape = tuple(reversed(shape))
        if kind in ("Q3_K", "Q4_K"):
            data = np.zeros((*numpy_shape[:-1], row_bytes), dtype=np.uint8)
            writer.add_tensor(tensor_name, data, raw_dtype=tensor_type)
        else:
            writer.add_tensor(tensor_name, np.zeros(numpy_shape, dtype=np.float32))

        expected_tensors.append({
            "name": tensor_name, "type": int(tensor_type),
            "shape": shape, "size_bytes": size_bytes,
        })
        if tensor_name.startswith("blk."):
            layer = int(tensor_name.split(".", 2)[1])
            layer_bytes[layer] += size_bytes
        else:
            pinned_bytes += size_bytes

    try:
        writer.write_header_to_file()
        writer.write_kv_data_to_file()
        writer.write_tensors_to_file()
    finally:
        writer.close()

    write_expected(path, {
        "version": 3,
        "metadata": metadata,
        "tensors": expected_tensors,
        "layer_bytes": layer_bytes,
        "pinned_bytes": pinned_bytes,
    })
    return path


def write_invalid(source):
    data = source.read_bytes()
    alignment_entry = b"general.alignment" + struct.pack("<II", 4, ALIGNMENT)
    if data.count(alignment_entry) != 1:
        raise ValueError("Alignment metadata entry not found exactly once")
    bad_alignment = data.replace(
        alignment_entry, b"general.alignment" + struct.pack("<II", 4, 24), 1,
    )
    fixtures = (
        ("bad_magic.gguf", b"FAIL" + data[4:], "bad magic"),
        ("unsupported_version.gguf", data[:4] + struct.pack("<I", 99) + data[8:], "unsupported version 99"),
        ("truncated_header.gguf", data[:16], "truncated header or data range"),
        ("bad_alignment.gguf", bad_alignment, "alignment must be a power of two"),
    )
    for name, payload, error in fixtures:
        path = OUTPUT / name
        path.write_bytes(payload)
        write_expected(path, {"error_contains": error})


if __name__ == "__main__":
    layers = write_valid("two_layers.gguf", LAYER_TENSORS)
    write_valid("with_pinned.gguf", LAYER_TENSORS + THIRD_LAYER + PINNED_TENSORS)
    write_invalid(layers)

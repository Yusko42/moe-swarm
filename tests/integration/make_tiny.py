"""Write a synthetic 48-block GGUF v3 fixture. Chat replies A...Z then EOS.

No training data or knowledge. For testing placement, streaming and limits only.
Usage: python3 make_tiny.py /path/to/qa-tiny.gguf
"""
from math import prod
from pathlib import Path
from string import ascii_uppercase
from struct import pack
import sys

WIDTH, BLOCKS = 64, 48
UINT, INT, FLOAT, STRING, ARRAY = 4, 5, 6, 8, 9


def string(text):
    data = text.encode()
    return pack("<Q", len(data)) + data


def array(kind, data):
    header = pack("<IQ", kind, len(data))
    if kind == STRING:
        return header + b"".join(map(string, data))
    fmt = {FLOAT: "f", INT: "i"}[kind]
    return header + pack(f"<{len(data)}{fmt}", *data)


def write(path):
    tokens = ["<unk>", "<s>", "</s>"] + [f"<0x{i:02X}>" for i in range(256)]
    tokens += ["▁"] + list(ascii_uppercase)
    types = [2, 3, 3] + [6] * 256 + [1] * 27
    template = ("{% for m in messages %}{{ m['role'] + ': ' + m['content'] + '\n' }}"
                "{% endfor %}{% if add_generation_prompt %}assistant: {% endif %}")
    kv = {
        "general.architecture": (STRING, string("llama")),
        "general.name": (STRING, string("QA synthetic alphabet")),
        "llama.attention.layer_norm_rms_epsilon": (FLOAT, pack("<f", 1e-5)),
        "tokenizer.ggml.model": (STRING, string("llama")),
        "tokenizer.ggml.tokens": (ARRAY, array(STRING, tokens)),
        "tokenizer.ggml.token_type": (ARRAY, array(INT, types)),
        "tokenizer.ggml.scores": (ARRAY, array(FLOAT, [0] * len(tokens))),
        "tokenizer.chat_template": (STRING, string(template)),
    }
    for key, value in {
        "llama.block_count": BLOCKS, "llama.context_length": 8192,
        "llama.embedding_length": WIDTH, "llama.feed_forward_length": WIDTH,
        "llama.attention.head_count": 1, "llama.attention.head_count_kv": 1,
        "tokenizer.ggml.bos_token_id": 1, "tokenizer.ggml.eos_token_id": 2,
        "tokenizer.ggml.unknown_token_id": 0,
    }.items():
        kv[key] = (UINT, pack("<I", value))

    # Zero attention and MLP tensors preserve the input via residual connections.
    # Each capital advances the output by one letter. Other inputs restart at A.
    embedding = [0.] * (WIDTH * len(tokens))
    output = embedding.copy()
    for row, token in enumerate(tokens):
        embedding[row * WIDTH + ascii_uppercase.find(token) + 1] = 1.
    for column, token in enumerate([*ascii_uppercase, "</s>"]):
        output[tokens.index(token) * WIDTH + column] = 8.

    norm = pack("<f", 1.) * WIDTH
    tensors = {
        "token_embd": ((WIDTH, len(tokens)), pack(f"<{len(embedding)}f", *embedding)),
        "output_norm": ((WIDTH,), norm),
        "output": ((WIDTH, len(tokens)), pack(f"<{len(output)}f", *output)),
    }
    for i in range(BLOCKS):
        for name in ("attn_norm", "ffn_norm"):
            tensors[f"blk.{i}.{name}"] = ((WIDTH,), norm)
        for name in ("attn_q", "attn_k", "attn_v", "attn_output", "ffn_gate", "ffn_up", "ffn_down"):
            tensors[f"blk.{i}.{name}"] = ((WIDTH, WIDTH), bytes(4 * WIDTH * WIDTH))

    with path.open("wb") as file:
        file.write(pack("<4sIQQ", b"GGUF", 3, len(tensors), len(kv)))
        for key, (kind, payload) in kv.items():
            file.write(string(key) + pack("<I", kind) + payload)
        offset = 0
        for name, (shape, data) in tensors.items():
            assert len(data) == 4 * prod(shape) and len(data) % 32 == 0
            file.write(string(name + ".weight") + pack("<I", len(shape)))
            file.write(pack(f"<{len(shape)}QIQ", *shape, 0, offset))  # GGML_TYPE_F32
            offset += len(data)
        file.write(bytes(-file.tell() % 32))
        for _, data in tensors.values():
            file.write(data)


if __name__ == "__main__":
    write(Path(sys.argv[1]))

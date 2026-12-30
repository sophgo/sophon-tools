"""Official CV84X6 DFSS GGUF Model Catalog (v1.0.0).

Covers all 29 models (48 ``.gguf`` files) published under
``open@sophgo.com:/ext_model_information/LLM/GGUF`` with exact byte sizes and
SHA-256 checksums from ``DFSS_INDEX.md`` / ``SHA256SUMS.txt``.
"""

from __future__ import annotations

from pathlib import Path

DFSS_GGUF_PREFIX = "open@sophgo.com:/ext_model_information/LLM/GGUF/"

EMBED_FAMILY = "qwen3-embedding-0.6b"


def _gguf_entry(
    *,
    model_id: str,
    title: str,
    kind: str,
    files: tuple[tuple[str, int, str], ...],
    quant: str,
    context: int | None = None,
    vision: bool = False,
    audio: bool = False,
    moe: bool = False,
    vector_family: str | None = None,
    verified: bool = True,
    reserved: bool = False,
    notes: str = "",
) -> dict:
    file_dicts = [
        {
            "dfss": f"{DFSS_GGUF_PREFIX}{rel}",
            "name": Path(rel).name,
            "install_as": Path(rel).name,
            "size_bytes": size,
            "sha256": sha256,
            "md5": None,
            "dflag": None,
        }
        for rel, size, sha256 in files
    ]
    total_size = sum(size for _, size, _ in files)
    entry: dict = {
        "id": model_id,
        "kind": kind,
        "title": title,
        "quant": quant,
        "dfss": file_dicts[0]["dfss"],
        "size_bytes": total_size,
        "sha256": file_dicts[0]["sha256"],
        "files": file_dicts,
        "prefix_cache": kind in ("chat", "ocr"),
        "vision": vision,
        "audio": audio,
        "moe": moe,
        "verified": verified,
        "reserved": reserved,
        "notes": notes,
    }
    if context is not None:
        entry["context"] = context
    if vector_family:
        entry["vector_family"] = vector_family
    return entry


#: All 29 official DFSS GGUF models (48 files, SHA-256 verified).
CATALOG: list[dict] = [
    # -- LLM / VLM (18 models, 31 files) -------------------------------------
    _gguf_entry(
        model_id="Qwen3-0.6B",
        title="Qwen3-0.6B (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        files=(
            ("Qwen3-0.6B/Qwen3-0.6B-Q4_K_M.gguf", 396705472,
             "ac2d97712095a558e31573f62f466a3f9d93990898b0ec79d7c974c1780d524a"),
        ),
        notes="超轻量 0.6B 对话模型，适合快速验证与低显存共存",
    ),
    _gguf_entry(
        model_id="Qwen3.5-4B",
        title="Qwen3.5-4B VLM (Q4_K_M + mmproj)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        vision=True,
        files=(
            ("Qwen3.5-4B/Qwen3.5-4B-Q4_K_M.gguf", 2740937888,
             "00fe7986ff5f6b463e62455821146049db6f9313603938a70800d1fb69ef11a4"),
            ("Qwen3.5-4B/Qwen3.5-4B-mmproj-BF16.gguf", 675569344,
             "302b92d565080b9cc0281186979ae75a7429ec23d14f6f7607a035539b21f3a6"),
        ),
        notes="推荐主力轻量 VLM（支持对话、视觉理解、文档 OCR 与 1/2/4 核切核）",
    ),
    _gguf_entry(
        model_id="Qwen3-8B",
        title="Qwen3-8B (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        files=(
            ("Qwen3-8B/Qwen3-8B-Q4_K_M.gguf", 5027783488,
             "d98cdcbd03e17ce47681435b5150e34c1417f50b5c0019dd560e4882c5745785"),
        ),
    ),
    _gguf_entry(
        model_id="Qwen3.5-9B",
        title="Qwen3.5-9B VLM (Q4_K_M + mmproj)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        vision=True,
        files=(
            ("Qwen3.5-9B/Qwen3.5-9B-Q4_K_M.gguf", 5680522464,
             "03b74727a860a56338e042c4420bb3f04b2fec5734175f4cb9fa853daf52b7e8"),
            ("Qwen3.5-9B/Qwen3.5-9B-mmproj-BF16.gguf", 921705024,
             "853698ce7aa6c7ba732478bad280240969ddf7b0fcbf93900046f63903a83383"),
        ),
        notes="中量级高质 VLM，支持对话、图像理解与文档 VLM-OCR",
    ),
    _gguf_entry(
        model_id="Qwen3.6-35B-A3B",
        title="Qwen3.6-35B-A3B MoE VLM (UD-Q4_K_M + mmproj)",
        kind="chat",
        quant="UD-Q4_K_M",
        context=65536,
        vision=True,
        moe=True,
        files=(
            ("Qwen3.6-35B-A3B/Qwen3.6-35B-A3B-UD-Q4_K_M.gguf", 22134528992,
             "ac0e2c1189e055faa36eff361580e79c5bd6f8e76bffb4ce547f167d53e31a61"),
            ("Qwen3.6-35B-A3B/Qwen3.6-35B-A3B-mmproj-BF16.gguf", 902822624,
             "356dfaa3111376a4f7165e32e8749713378d1700b37cf52e0c50d9f23322334d"),
        ),
        notes="旗舰 35B MoE 多模态大模型，支持双芯 TP=2/PP=2 加速",
    ),
    _gguf_entry(
        model_id="Qwen3.8-27B",
        title="Qwen3.8-27B VLM (UD-Q4_K_M + mmproj + MTP)",
        kind="chat",
        quant="UD-Q4_K_M",
        context=65536,
        vision=True,
        files=(
            ("Qwen3.8-27B/Qwen3.8-27B-UD-Q4_K_M.gguf", 16564259744,
             "1bce504dfecd84153666928a41d8a66706f0158d3a317bc5196b72819d7dc529"),
            ("Qwen3.8-27B/Qwen3.8-27B-mmproj-BF16.gguf", 931146432,
             "83ee4f4f205fa514161778c41df1ea14144faa0f713510893b63c2395f5c2d53"),
            ("Qwen3.8-27B/mtp-Qwen3.8-27B-Q4_0.gguf", 1369590656,
             "50d9ce5a6da381bbcfb31061cf73df94a90e6faf8efeddee379a9cb8f1501c6e"),
        ),
    ),
    _gguf_entry(
        model_id="Qwen4-35B-A3B",
        title="Qwen4-35B-A3B MoE (UD-Q4_K_M 双分片)",
        kind="chat",
        quant="UD-Q4_K_M",
        context=65536,
        moe=True,
        files=(
            ("Qwen4-35B-A3B/Qwen4-35B-A3B-UD-Q4_K_M-00001-of-00002.gguf", 23664328800,
             "d37d19099ff3c2eebc58c0bea9e0919fb4a1a4697d61e6081660762489b5f433"),
            ("Qwen4-35B-A3B/Qwen4-35B-A3B-UD-Q4_K_M-00002-of-00002.gguf", 11520258240,
             "419b93856e79a6f2338160d98d3b6b75042c57786af92c3010405b7b808dc4b4"),
        ),
        notes="0-ION Host PLE + HC/QSA 架构，64GB 单芯或双芯 TP/PP 畅跑",
    ),
    _gguf_entry(
        model_id="Gemma-4-E2B-it",
        title="Gemma-4-E2B-it (Q8_0 + mmproj + MTP)",
        kind="chat",
        quant="Q8_0",
        context=32768,
        vision=True,
        audio=True,
        files=(
            ("Gemma-4-E2B-it/ggml-org_gemma-4-E2B-it-Q8_0.gguf", 4967491520,
             "c36d5e6be0d91124d8b995f5ad4e1ab0d307f6d95cdd08308820350dbd96ad15"),
            ("Gemma-4-E2B-it/ggml-org_mmproj-gemma-4-E2B-it-BF16.gguf", 986833696,
             "81a9cc75a12f1cd9fa91d69896794e1791489c423a59fbf0d50cf5ad633493c0"),
            ("Gemma-4-E2B-it/ggml-org_mtp-gemma-4-E2B-it-Q8_0.gguf", 97817696,
             "c4fba8d43b40c9fab8c3db15ca6ef00fd28192208753f1f038269c176437068a"),
        ),
    ),
    _gguf_entry(
        model_id="Gemma-4-E4B-it",
        title="Gemma-4-E4B-it (Q8_0 + mmproj + MTP)",
        kind="chat",
        quant="Q8_0",
        context=32768,
        vision=True,
        audio=True,
        files=(
            ("Gemma-4-E4B-it/ggml-org_gemma-4-E4B-it-Q8_0.gguf", 8031237344,
             "49008e7cc7edadf154c8748904a89ee86eb6905d220aac568f6b7b92ca6aa0c6"),
            ("Gemma-4-E4B-it/ggml-org_mmproj-gemma-4-E4B-it-BF16.gguf", 991552288,
             "fc1c6a1b566041bf41268b388bf59f0431ab86b3f4a7e34e996c0b4772509e37"),
            ("Gemma-4-E4B-it/ggml-org_mtp-gemma-4-E4B-it-Q8_0.gguf", 98653280,
             "f38ae62962657c7a6303c49bbb147e9ae23634e911cfa532fac0818c2e18b665"),
        ),
    ),
    _gguf_entry(
        model_id="MiniCPM-V-4.7-1B",
        title="MiniCPM-V-4.7-1B VLM (Q4_K_M + mmproj)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        vision=True,
        files=(
            ("MiniCPM-V-4.7-1B/MiniCPM-V-4_7-1B-Q4_K_M.gguf", 672003680,
             "f18f594747e5317ab490cff9c06339c9cfb89acbe2f02ebc48a4e167bc23576d"),
            ("MiniCPM-V-4.7-1B/mmproj-model-f16.gguf", 1110117984,
             "fb9cc047a3cdad5317fd8433a4aeda2d22f00f02ca4bd93b34ad84165b25a900"),
        ),
        notes="超轻端侧多模态 VLM，支持图文对话与 OCR",
    ),
    _gguf_entry(
        model_id="MiniCPM-V-4.7-35B-A3B",
        title="MiniCPM-V-4.7-35B-A3B MoE VLM (Q4_K_M + mmproj)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        vision=True,
        moe=True,
        files=(
            ("MiniCPM-V-4.7-35B-A3B/MiniCPM-V-4_7-35B-A3B-Q4_K_M.gguf", 21166255008,
             "9ecf91e814d7e9adc64325b1b65f8628a9b1bb8da4f61a92869ca7489bfd888e"),
            ("MiniCPM-V-4.7-35B-A3B/MiniCPM-V-4_7-mmproj-f16.gguf", 1119575840,
             "bff3b688e14c300eca273092c37c50a0ddfcc2054e079af1a0480edeed5d20f1"),
        ),
    ),
    _gguf_entry(
        model_id="MiniCPM5-1B",
        title="MiniCPM5-1B (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        files=(
            ("MiniCPM5-1B/MiniCPM5-1B-Q4_K_M.gguf", 688069888,
             "b84e7f8b69652e628c197cc8ba1003bda973684019f24de1acce9888b0d015d9"),
        ),
    ),
    _gguf_entry(
        model_id="MiniCPM5-2B",
        title="MiniCPM5-2B (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        files=(
            ("MiniCPM5-2B/MiniCPM5-2B-Q4_K_M.gguf", 1561321440,
             "585590df86499a149dfa6e1893f84521f89205fbc93244e450e6cf92362f0a32"),
        ),
    ),
    _gguf_entry(
        model_id="MiniCPM5-15B-A2.5B",
        title="MiniCPM5-15B-A2.5B MoE (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        moe=True,
        files=(
            ("MiniCPM5-15B-A2.5B/MiniCPM5-15B-A2.5B-Q4_K_M.gguf", 9115883936,
             "658e7b698a9ad0a7bd061b9a676a48c5c6acc0cf8bb98e327d6b3c8b306cf523"),
        ),
    ),
    _gguf_entry(
        model_id="OLMoE-1B-7B",
        title="OLMoE-1B-7B MoE (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=4096,
        moe=True,
        files=(
            ("OLMoE-1B-7B/olmoe-1b-7b-0924-instruct-q4_k_m.gguf", 4213512672,
             "8c310f1435a1222338fd2d3d974975be9cd908180b644bab0c2a94da1ac32f3f"),
        ),
    ),
    _gguf_entry(
        model_id="LFM2-1.2B",
        title="LFM2-1.2B (Q4_K_M)",
        kind="chat",
        quant="Q4_K_M",
        context=32768,
        files=(
            ("LFM2-1.2B/LFM2-1.2B-Q4_K_M.gguf", 730893248,
             "55175400e3f509a9616227afeffd58d87e80b9f628a5d3d54ada884d85221fed"),
        ),
    ),
    _gguf_entry(
        model_id="Muse-Glimmer-1.5-30B",
        title="Muse-Glimmer-1.5-30B (UD-Q4_K_XL)",
        kind="chat",
        quant="UD-Q4_K_XL",
        context=32768,
        files=(
            ("Muse-Glimmer-1.5-30B/Muse-Glimmer-1.5-30B-UD-Q4_K_XL.gguf", 15686273120,
             "638bff03d01a73b9a6efb869f8044e629f42664e947d1fc41956cdc192d584fa"),
        ),
    ),
    _gguf_entry(
        model_id="NemoChonk-Nano-95B-A7B-Preview",
        title="NemoChonk-Nano-95B-A7B MoE (UD-Q4_K_XL 双分片)",
        kind="chat",
        quant="UD-Q4_K_XL",
        context=32768,
        moe=True,
        files=(
            ("NemoChonk-Nano-95B-A7B-Preview/NemoChonk-Nano-95B-A7B-Preview-UD-Q4_K_XL-00001-of-00002.gguf",
             49524185280,
             "acaa1922b5c5ec587179a7781ae1d144a985b7929406e9a21c4d59dc0a594c8d"),
            ("NemoChonk-Nano-95B-A7B-Preview/NemoChonk-Nano-95B-A7B-Preview-UD-Q4_K_XL-00002-of-00002.gguf",
             3858659584,
             "c874ab8b2eac25887ac94889ef1bf966f91945e35f107f020d1f1b84b94ff5c4"),
        ),
        notes="超大 95B MoE，推荐 64GB 单芯 TPU+VPP 双堆或双芯 TP/PP 运行",
    ),

    # -- Embedding (4 models, 6 files) ---------------------------------------
    _gguf_entry(
        model_id="Qwen3-Embedding-0.6B",
        title="Qwen3-Embedding-0.6B (Q8_0)",
        kind="embedding",
        quant="Q8_0",
        context=2048,
        vector_family=EMBED_FAMILY,
        files=(
            ("Qwen3-Embedding-0.6B/Qwen3-Embedding-0.6B-Q8_0.gguf", 639150592,
             "06507c7b42688469c4e7298b0a1e16deff06caf291cf0a5b278c308249c3e439"),
        ),
        notes="推荐知识库向量模型（1024 维，支持 MRL 截断，与旧版同向量空间）",
    ),
    _gguf_entry(
        model_id="BGE-M3",
        title="BGE-M3 (Q8_0)",
        kind="embedding",
        quant="Q8_0",
        context=8192,
        vector_family="bge-m3",
        files=(
            ("BGE-M3/bge-m3-q8_0.gguf", 634553760,
             "aa473d51f451a22f0fcf39ba3330c14bed38a385712b1113440f69df4047a173"),
        ),
        notes="多语种双向 BERT 向量模型（1024 维）",
    ),
    _gguf_entry(
        model_id="Nomic-Embed-Text-v1.5",
        title="Nomic-Embed-Text-v1.5 (Q8_0)",
        kind="embedding",
        quant="Q8_0",
        context=2048,
        vector_family="nomic-embed-text-v1.5",
        files=(
            ("Nomic-Embed-Text-v1.5/nomic-embed-text-v1.5.Q8_0.gguf", 146146432,
             "3e24342164b3d94991ba9692fdc0dd08e3fd7362e0aacc396a9a5c54a544c3b7"),
        ),
        notes="轻量 139 MiB 英文/多语向量模型（768 维）",
    ),
    _gguf_entry(
        model_id="WeMM-Embedding-Omni-0.9B",
        title="WeMM-Embedding-Omni-0.9B 多模态向量 (Q8_0 + mmproj + audio)",
        kind="embedding",
        quant="Q8_0",
        context=2048,
        vision=True,
        audio=True,
        vector_family="wemm-embedding-omni-0.9b",
        files=(
            ("WeMM-Embedding-Omni-0.9B/language-Q8_0.gguf", 1268517216,
             "f37cbdb2a1f0b29364f41d606cce5ea73ae95db65caa948587821bab21023834"),
            ("WeMM-Embedding-Omni-0.9B/mmproj.gguf", 204986688,
             "849e9e10dc96d2a71e71efcc0a54fc63d6926e9a11dde028e6dff126b5eda925"),
            ("WeMM-Embedding-Omni-0.9B/audio.gguf", 216005024,
             "7fc0a6d5a8c1b11d533663dfa969526e0d77e8635e8245930310eb73124f54ab"),
        ),
        notes="图文多模态跨模态检索向量模型",
    ),

    # -- Reranker (1 model, 1 file) ------------------------------------------
    _gguf_entry(
        model_id="Qwen3-Reranker-0.6B",
        title="Qwen3-Reranker-0.6B (BF16)",
        kind="rerank",
        quant="BF16",
        context=2048,
        files=(
            ("Qwen3-Reranker-0.6B/Qwen3-Reranker-0.6B-bf16.gguf", 1197634080,
             "21e9be337193a0d684b6b5ba61b34d2b3c1881a4e4b1961753a177f33679aa29"),
        ),
        notes="无损 BF16 语义重排模型，适配知识库精排与 /v1/rerank",
    ),

    # -- ASR & Audio (3 models, 4 files) -------------------------------------
    _gguf_entry(
        model_id="Qwen3-ASR-1.7B",
        title="Qwen3-ASR-1.7B (Q8_0 + audio mmproj)",
        kind="asr",
        quant="Q8_0",
        context=4096,
        audio=True,
        files=(
            ("Qwen3-ASR-1.7B/Qwen3-ASR-1.7B-Q8_0.gguf", 2165035232,
             "cd5f5ce9d7c9c03ff47d54d7f2726e63a39e61e3001640c5d08b6e4d3aed1e6d"),
            ("Qwen3-ASR-1.7B/mmproj-Qwen3-ASR-1.7B-Q8_0.gguf", 355709376,
             "24eaf9a96fa94fe36ed0c1de68d44cccdb3f2229ee614e5b1b5bab951bc37883"),
        ),
        notes="多语种高精度语音识别（llama-server + audio mmproj）",
    ),
    _gguf_entry(
        model_id="CAM++",
        title="CAM++ 声纹编码器 (F16)",
        kind="asr",
        quant="F16",
        audio=True,
        reserved=True,
        files=(
            ("CAM++/campplus_cn_common-F16.gguf", 14273696,
             "99f86e8b95f3bcec9fb7b87ac3c8d62231f0a6d975235a904c8fb309da4e0f71"),
        ),
        notes="FunASR 中文 192d 声纹编码器权重",
    ),
    _gguf_entry(
        model_id="Chatterbox",
        title="Chatterbox Audio+Speaker mmproj (F16)",
        kind="tts",
        quant="F16",
        audio=True,
        reserved=True,
        files=(
            ("Chatterbox/mmproj-chatterbox-F16.gguf", 595185120,
             "e2bc7506753d8f4ad6f66afe8fb27fdea4256c9a88a37386303e97e0c4a9f492"),
        ),
        notes="预留扩展位（audio.cpp /v1/audio/speech）",
    ),

    # -- Diffusion / Reserved Image Gen (3 models, 6 files) ------------------
    _gguf_entry(
        model_id="SD-1.5",
        title="Stable Diffusion 1.5 (F16)",
        kind="image_gen",
        quant="F16",
        reserved=True,
        files=(
            ("SD-1.5/stable-diffusion-v1-5-pruned-emaonly-f16.gguf", 2132586944,
             "cdf3121ce4244418baad7dca6a981f7100281b0fdfaf3baea5b0dd7d9f2ea95f"),
        ),
        notes="预留扩展位（stable-diffusion.cpp /v1/images/generations）",
    ),
    _gguf_entry(
        model_id="Z-Image-Turbo",
        title="Z-Image-Turbo (Q4_K_M DiT + Qwen3-4B TE)",
        kind="image_gen",
        quant="Q4_K_M",
        reserved=True,
        files=(
            ("Z-Image-Turbo/z-image-turbo-Q4_K_M.gguf", 3850130496,
             "4ab6bceb1f0b82c9e725f123848018eac662a6fc1d467c019e13e701afb7b55c"),
            ("Z-Image-Turbo/Qwen3-4B-Instruct-2507-Q4_K_M.gguf", 2497281120,
             "3605803b982cb64aead44f6c1b2ae36e3acdb41d8e46c8a94c6533bc4c67e597"),
        ),
        notes="预留扩展位（stable-diffusion.cpp /v1/images/generations）",
    ),
    _gguf_entry(
        model_id="MiniMax-H3",
        title="MiniMax-H3 (Image + Video DiT + Qwen3-VL-32B TE)",
        kind="image_gen",
        quant="UD-Q4_K_XL",
        reserved=True,
        files=(
            ("MiniMax-H3/minimax_h3_image_pruned-UD-Q4_K_XL.gguf", 13607428832,
             "90616d8cef7d4c234485c17ba63db85db1cbe38f50400e66e704060c2494ffdd"),
            ("MiniMax-H3/minimax_h3_fl2va_pruned-Q4_K.gguf", 11420663904,
             "dd948e08ad0ba3c71bd42f368e283dd82e790f5122a63b276e22a3e0283d0c10"),
            ("MiniMax-H3/qwen3vl_32b_minimax_h3-Q4_K_M.gguf", 18218065024,
             "11e6efe70a57ce7f4838c47bdbd1a1c4b8ce10e2b7747f1b065990b70f4b05fc"),
        ),
        notes="预留扩展位（stable-diffusion.cpp /v1/images/generations）",
    ),
]

REQUIRED_FILES: dict[str, tuple[str, ...]] = {
    entry["id"]: tuple(f["name"] for f in entry["files"])
    for entry in CATALOG
    if len(entry.get("files") or ()) > 1
}


def missing_required(model_id: str, directory: Path) -> list[str]:
    required = REQUIRED_FILES.get(model_id)
    if not required:
        return []
    return [name for name in required if not (directory / name).is_file()]

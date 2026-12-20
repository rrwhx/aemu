#!/usr/bin/env bash
# Print the verified local model path for LLAMA_MODEL. Keep progress on stderr.
set -euo pipefail
if (( $# != 2 )); then
    cat >&2 <<EOF
usage: $0 LLAMA_DIR MODEL
  stories15m-q4  stories15m-q8  stories42m  stories42m-q4-k  stories42m-q5-k  stories42m-q6-k
  stories42m-iq4-nl  stories42m-iq4-xs  stories42m-mxfp4
  gpt2-q4-1  gpt2-q3-k-s  pythia-70m  smollm2  qwen2.5  qwen3  qwen3-q4-k-m  qwen3-q6-k
  smolvlm  tiny-mixtral  mixtral-4x248m
EOF
    exit 2
fi
here=$(dirname "$(realpath "$0")")
dir=$(realpath "$1")
mkdir -p "$dir"/{model,tmp}
export TMPDIR="$dir/tmp"
cd "$dir/model"

fetch() {
    local path=$1 repo=$2 sha=$3
    if [[ ! -f $path ]]; then
        curl -fL --retry 3 --retry-all-errors "https://huggingface.co/$repo?download=true" \
            -o "$path.part" >&2
        echo "$sha  $path.part" | sha256sum -c - >&2
        mv "$path.part" "$path"
    else
        echo "$sha  $path" | sha256sum -c - >&2
    fi
}

stories=ggml-org/models-moved/resolve/499bc8821c6b12b4e53c5bffcb21ec206f212d81/tinyllamas
model=$2.gguf
case "$2" in
    stories15m-q4|stories42m|stories42m-q[456]-k|\
    stories42m-iq4-nl|stories42m-iq4-xs|stories42m-mxfp4)
        fetch stories15m-q4.gguf "$stories/stories15M-q4_0.gguf" \
            66967fbece6dbe97886593fdbb73589584927e29119ec31f08090732d1861739
        if [[ $2 == stories42m* ]]; then
            suffix=${2#stories42m-}
            format=${suffix//-/_}
            options=()
            case $2 in
                stories42m) format=Q4_0 ;;
                stories42m-mxfp4)
                    # b6500 only selects MXFP4 for experts by default.
                    # Force it on the dense matrices in Stories42M.
                    format=MXFP4_MOE
                    options=(--pure) ;;
            esac
            fetch stories42M.bin karpathy/tinyllamas/resolve/0bd21da7698eaf29a0d7de3992de8a46ef624add/stories42M.bin \
                9f65a1000e17d0bc167dd6332e0ce5119a0222a3d920cead5bce413bfab2ee7b
            "$dir/cpu/bin/llama-convert-llama2c-to-ggml" --copy-vocab-from-model stories15m-q4.gguf \
                --llama2c-model stories42M.bin --llama2c-output-model "$TMPDIR/stories42M.gguf" >&2
            "$dir/cpu/bin/llama-quantize" "${options[@]}" "$TMPDIR/stories42M.gguf" \
                "$model" "${format^^}" >&2
        fi ;;
    stories15m-q8)
        fetch "$model" "$stories/stories15M-q8_0.gguf" \
            2eda49203f2f044f3dddf29a7dd7cc861ef5a0340f518a19613d73ba6d9c06b6 ;;
    gpt2-q4-1|gpt2-q3-k-s)
        repo=RichardErkhov/openai-community_-_gpt2-gguf/resolve/03c7acbc523a4b358c8aad715da707e12c47ad6b
        if [[ $2 == gpt2-q4-1 ]]; then
            fetch "$model" "$repo/gpt2.Q4_1.gguf" \
                e1cd474cd18aa530bd5996cc4c0c15743fbbc1a268563f9dae47d58ed2e3e6e1
        else
            fetch "$model" "$repo/gpt2.Q3_K_S.gguf" \
                580e5632dbd3e775c88b8ea5c09d66b143ce7d0307b5f0da72af2bfdb6f5922e
        fi ;;
    pythia-70m)
        repo=warriorknight3/pythia-70m-Q4_K_M-GGUF/resolve/ba4a120b4593c70f38bb7a0b788d564266f9a4f1
        fetch "$model" "$repo/pythia-70m-q4_k_m.gguf" \
            c779e3629ed421d67b18c4e1e16055c0e64926223fd0fab30b26c38a06a2ccc9 ;;
    smollm2)
        repo=bartowski/SmolLM2-135M-Instruct-GGUF/resolve/09816acd5d99df7be770d85ea30822623dab342c
        fetch "$model" "$repo/SmolLM2-135M-Instruct-Q4_0.gguf" \
            bcc3af2849ad6095af57e9b5cd43775256efdc66e306acb529172f92d0c04b03 ;;
    tiny-mixtral)
        repo=RichardErkhov/TitanML_-_tiny-mixtral-gguf/resolve/506f6e3845de4fa71d57d48af1886df64791d45b
        fetch "$model" "$repo/tiny-mixtral.Q4_0.gguf" \
            78d56f618faf0ff5ea49ed3c6c5aa8fea913b94b6b7500461583936acc6c69eb ;;
    mixtral-4x248m)
        repo=RichardErkhov/Isotonic_-_TinyMixtral-4x248M-MoE-gguf/resolve/ebbfe546c3cbe11f93b23e8a0a617b4eeb983da0
        fetch "$model" "$repo/TinyMixtral-4x248M-MoE.Q4_0.gguf" \
            41d09e860e254dcc4e8aa145d5f41c2aefddb44269c9a1f6466472c68fde7668 ;;
    qwen3)
        repo=Qwen/Qwen3-0.6B-GGUF/resolve/23749fefcc72300e3a2ad315e1317431b06b590a
        fetch "$model" "$repo/Qwen3-0.6B-Q8_0.gguf" \
            9465e63a22add5354d9bb4b99e90117043c7124007664907259bd16d043bb031 ;;
    qwen3-q4-k-m|qwen3-q6-k)
        repo=bartowski/Qwen_Qwen3-0.6B-GGUF/resolve/60b85c0e3d8fe0f6474f406922a26d12aca4550d
        if [[ $2 == qwen3-q4-k-m ]]; then
            fetch "$model" "$repo/Qwen_Qwen3-0.6B-Q4_K_M.gguf" \
                9acfc1e001311f34b4252001b626f2e466d592a42065f66571bff3790d4e1b14
        else
            fetch "$model" "$repo/Qwen_Qwen3-0.6B-Q6_K.gguf" \
                21e95febea68b223089e2382378e8c3155e587f5a6618ae3595e3d00c6885575
        fi ;;
    smolvlm)
        repo=ggml-org/SmolVLM-256M-Instruct-GGUF/resolve/b9e4379657e1450d04d02eec8e345667265b0a00
        fetch "$model" "$repo/SmolVLM-256M-Instruct-Q8_0.gguf" \
            2a31195d3769c0b0fd0a4906201666108834848db768af11de1d2cef7cd35e65
        fetch smolvlm-vision.gguf "$repo/mmproj-SmolVLM-256M-Instruct-Q8_0.gguf" \
            7e943f7c53f0382a6fc41b6ee0c2def63ba4fded9ab8ed039cc9e2ab905e0edd
        python3 "$here/model_data.py" "$dir/model" ;;
    qwen2.5)
        repo=Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/9217f5db79a29953eb74d5343926648285ec7e67
        fetch "$model" "$repo/qwen2.5-0.5b-instruct-q4_0.gguf" \
            7671c0c304e6ce5a7fc577bcb12aba01e2c155cc2efd29b2213c95b18edaf6ed ;;
    *) echo "Unknown model $2" >&2; exit 2 ;;
esac
realpath "$model"

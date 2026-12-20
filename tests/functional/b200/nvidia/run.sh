#!/usr/bin/env bash
# Run a single sample. Check the guest result and the actual GPU submissions.
set -euo pipefail
if (( $# < 5 )); then
    echo "usage: $0 EMULATOR VMLINUX INITRD LOG_DIR SAMPLE [SAMPLE_ARGS ...]" >&2
    exit 2
fi
emu=$1 kernel=$2 initrd=$3 out=$4 sample=$5
shift 5
mkdir -p "$out"
args=()
min_grids=1
debug=gb100
tensor_op=
fault=0
devices=(-device "gb100-pci${GB100_VRAM:+,vram=$GB100_VRAM}")
# b5046 cannot use fused attention for all model head widths. Keep
# both reference and guest on the same attention path.
flash=1
cli_attention=(-fa)
probe_attention=()
if [[ ( $sample == llama-probe || $sample == llama-cli ) && ${1:-} == --no-fa ]]; then
    flash=0
    cli_attention=()
    probe_attention=(--no-fa)
    shift
fi
prefill=0
mount_probe() {
    capture=$(mktemp -d "$out/probe.XXXXXXXX")
    devices+=(-device "virtio-9p-pci,path=$capture,mount_tag=probe,readonly=off")
}

case "$sample" in
    nvidia-smi)
        (( $# == 0 )) || { echo "nvidia-smi takes no sample arguments" >&2; exit 2; }
        min_grids=0
        args=(-L --then nvidia-smi --query-gpu=name,pci.bus_id,driver_version,memory.total,memory.free,pstate
              --format=csv,noheader,nounits --then nvidia-smi --then nvidia-smi -q)
        expect=('GPU 0: NVIDIA B200' 'NVIDIA-SMI' 'Processes:' 'BAR1 Memory Usage') ;;
    hostAtomics)
        debug=gb100,gb100_cmd
        expect=('host native atomics full=0' 'AEMU_HOST_ATOMICS_OK') ;;
    clients)
        min_grids=8
        fault=7
        expect=('Both clients live' 'Context switch passed' 'Child trap observed'
                'Parent survived' 'Concurrent clients passed') ;;
    managed)
        if (( $# != 1 )) || [[ $1 != pressure && $1 != counters ]]; then
            echo "Specify pressure or counters for the managed memory test" >&2
            exit 2
        fi
        min_grids=2
        expect=("Managed $1 passed pages=") ;;
    deviceQuery|deviceQueryDrv)
        min_grids=0
        expect=('Result = PASS' 'NVIDIA B200') ;;
    vectorAdd)
        expect=() ;;
    matrixMul)
        args=(-wA=64 -hA=32 -wB=32 -hB=64)
        min_grids=301
        expect=('Result = PASS') ;;
    reduction)
        args=(-n=8192 -threads=128 -kernel=7 -type=int)
        min_grids=101
        expect=('GPU result =' 'CPU result =' 'Test passed') ;;
    simpleAtomicIntrinsics)
        expect=() ;;
    simpleStreams)
        args=(-sync_method=0 -use_cuda_malloc_host)
        min_grids=501
        expect=('non-streamed:' '4 streams:') ;;
    transpose)
        args=(-dimX=64 -dimY=64)
        min_grids=808
        expect=('Test passed') ;;
    scan)
        min_grids=33
        expect=('Shutting down...') ;;
    matrixMulCUBLAS)
        args=(-sizemult=1)
        min_grids=31
        expect=('Comparing CUBLAS Matrix Multiply with CPU results: PASS') ;;
    cdpSimpleQuicksort)
        args=(-num_items=1024)
        min_grids=4
        expect=('Running quicksort on' 'Validating results: OK') ;;
    cudaTensorCoreGemm)
        expect=('high performance kernel compute_gemm' 'Verifying correctness of the computations...' 'TFLOPS:') ;;
    operations)
        min_grids=21
        expect=('Packed arithmetic and 64-bit warp matches passed'
                'Launch geometry passed' 'CUDA operations passed')
        if [[ ${1:-} == trap ]]; then
            fault=7
            args=(trap --then operations)
            set --
            min_grids=22
            expect+=('Trap returned 719')
        fi ;;
    peer)
        devices=(-device gb100-pci -device gb100-pci,vram=1G)
        min_grids=3
        expect=('Independent devices passed' 'Staged copy passed' 'Peer kernel and copy passed') ;;
    precision)
        min_grids=3
        expect=('FP16 BF16 FP4 FP8 round trips passed values=128'
                'MMA FP16 passed values=128' 'MMA BF16 passed values=128') ;;
    texture)
        min_grids=5
        expect=('Linear and pitched textures passed values=96'
                'Array texture and surface passed values=5994'
                'Normalized texture passed values=128' '1D filtering and surface passed values=74') ;;
    trtNvfp4)
        tensor_op=TC_F4
        expect=('TRT NVFP4 passed outputs=8192') ;;
    trtConv)
        min_grids=4
        expect=('TRT dynamic convolution passed elements=4456') ;;
    trtMnist)
        min_grids=11
        expect=('TRT MNIST correct=10 logits=10') ;;
    trtInt8|trtFp8)
        tensor_op=TC_I8
        [[ $sample == trtFp8 ]] && tensor_op=TC_F8
        min_grids=2
        expect=('TRT attention outputs=8192') ;;
    trtResNet18|trtVit)
        min_grids=2
        expect=('TRT vision class=258 logits=1000') ;;
    tensorrt)
        min_grids=2
        expect=('TRT plan bytes=' 'TRT linear ReLU passed elements=1024') ;;
    vit)
        min_grids=100
        expect=('ViT class=258 blocks=12 checks=26') ;;
    fusion)
        expect=('cuDNN heuristic A candidates=' 'cuDNN executing graph workspace='
                'cuDNN conv residual ReLU passed elements=8192') ;;
    convolution)
        min_grids=9
        expect=('cuDNN FP32 passed elements=256' 'cuDNN batch normalization passed elements=256'
                'cuDNN max pooling passed elements=64' 'cuDNN FP16 passed elements=512'
                'cuDNN NHWC FP16 passed elements=8192'
                'cuDNN BF16 passed elements=512' 'cuDNN grouped FP32 passed elements=512'
                'cuDNN INT8 passed elements=512' 'cuDNN convolution passed') ;;
    resnet50)
        min_grids=174
        expect=('ResNet-50 class=258 convs=53 checks=125') ;;
    resnet18)
        min_grids=68
        expect=('ResNet-18 class=258 convs=20 checks=51') ;;
    mnist)
        min_grids=99
        expect=('ONNX reference passed logits=10' 'MNIST correct=10/10 elements=227150') ;;
    fft)
        min_grids=2
        expect=('cuFFT forward and inverse passed') ;;
    sparse)
        min_grids=6
        expect=('cuSPARSELt 2:4 FP16 GEMM passed' 'cuSPARSELt 2:4 INT8 GEMM passed'
                'cuSPARSELt 2:4 FP8 GEMM passed') ;;
    cooperative)
        expect=('Cooperative grid passed') ;;
    dynamic)
        min_grids=13
        expect=('Dynamic child launches passed') ;;
    conditional)
        min_grids=12
        expect=('Conditional type=0 passed' 'Conditional type=1 passed' 'Conditional type=2 passed') ;;
    deviceGraph)
        min_grids=12
        expect=('Device graph tail launch passed' 'Device graph fire and forget passed') ;;
    dependent)
        min_grids=9
        expect=('Dependent launch passed' 'Captured kernels passed' 'Cluster ranks passed') ;;
    blackwell)
        min_grids=4
        expect=('TMA gather4 and scatter4 passed' 'TMA im2col and bulk reduction passed'
                'TMA max reduction passed' 'Fused SM100 attention passed') ;;
    tile)
        min_grids=10
        expect=('Managed TMA load and store passed' 'Two-CTA multicast passed'
                'Paired gather4 multicast passed'
                'Cluster exchange passed' 'Linear multicast and masked store passed'
                'Interleaved TMA pair passed'
                'Interleaved IM2COL and OOB FMA passed'
                'Wide IM2COL W and W128 passed') ;;
    vmGraph)
        min_grids=779
        expect=('VMM aliases passed')
        if [[ ${1:-} == readonly || ${1:-} == unmap ]]; then
            # Check the faulting address and recovery in a new process.
            fault=2
            min_grids=3
            args=("$1" --then vectorAdd)
            expect+=('Access fault returned' '/vectorAdd exit=0')
            set --
        else
            expect+=('CUDA Graph replay passed' 'Async pool passed' 'Managed prefetch passed'
                     'Managed replay passed' 'Managed async transfer passed')
        fi ;;
    transformer)
        min_grids=12
        expect=('RMSNorm passed' 'Causal softmax passed' 'Attention passed' 'Transformer block passed') ;;
    stories)
        expect=('Stories260K passed steps=') ;;
    inference)
        : "${LLAMA_DIR:?Set LLAMA_DIR to the --inference build directory}"
        : "${LLAMA_MODEL:?Set LLAMA_MODEL to the GGUF file in the guest image}"
        expect=('Inference passed' 'CUDA0 model buffer size' 'CUDA0 KV buffer size')
        case ${LLAMA_MODEL##*/} in
            stories42m-iq4-nl.gguf) expect+=('type iq4_nl:') ;;
            stories42m-iq4-xs.gguf) expect+=('type iq4_xs:') ;;
            stories42m-mxfp4.gguf)  expect+=('type mxfp4:') ;;
        esac
        args=(/model.gguf)
        cpu_args=("$LLAMA_MODEL")
        steps=3
        request=
        case ${LLAMA_MODEL##*/} in
            smolvlm.gguf)
                args+=(/vision.gguf /dog.jpg)
                cpu_args+=("$LLAMA_DIR/model/smolvlm-vision.gguf" "$LLAMA_DIR/model/dog.jpg")
                expect+=('CLIP using CUDA0 backend' 'Image prompt tokens=') ;;
            *)
                if (( $# )); then
                    if [[ $1 != q4 && $1 != q8 && $1 != f16 ]]; then
                        echo "Specify f16, q4 or q8 for the multi-turn KV test" >&2
                        exit 2
                    fi
                    args+=("$1")
                    cpu_args+=("$1")
                    kv_format=$1
                    kv_type=$kv_format
                    if [[ $kv_type != f16 ]]; then
                        kv_type+=_0
                    fi
                    expect+=("K ($kv_type)" "V ($kv_type)")
                    shift
                    if [[ ${1:-} == --batch ]]; then
                        args+=(--batch)
                        cpu_args+=(--batch)
                        expect+=('Batch passed prefix=' 'requests=4 reused=1')
                        steps=10
                        shift
                    elif [[ ${1:-} == --prefill ]]; then
                        case ${LLAMA_MODEL##*/} in
                            qwen3-q6-k.gguf|stories42m-iq4-nl.gguf|\
                            stories42m-iq4-xs.gguf|stories42m-mxfp4.gguf) ;;
                            *)
                                echo "Audit Qwen3 Q6_K or Stories42M IQ4_NL, IQ4_XS or MXFP4" >&2
                                exit 2 ;;
                        esac
                        export PYTHONPATH="$LLAMA_DIR/src/gguf-py${PYTHONPATH:+:$PYTHONPATH}"
                        python3 -c 'import gguf, numpy'
                        mount_probe
                        prefill=1
                        steps=1
                        cpu_args+=(--prefill "$out/cpu.dat")
                        args+=(--prefill /probe/gpu.dat)
                        shift
                        if [[ ${1:-} == --request && ${2:-} =~ ^[0-3]$ ]]; then
                            request=$2
                            args+=(--request "$2")
                            cpu_args+=(--request "$2")
                            shift 2
                        fi
                    else
                        expect+=('KV prefix reused at position=')
                        steps=6
                    fi
                fi ;;
        esac
        if (( $# )); then
            echo "Unexpected inference arguments" >&2
            exit 2
        fi
        "$LLAMA_DIR/cpu/bin/inference" "${cpu_args[@]}" >"$out/cpu.log" 2>&1
        if [[ -n $request ]]; then
            steps=$(sed -n "s/^Isolated request=$request steps=\([1-9][0-9]*\)$/\1/p" "$out/cpu.log")
            [[ $steps =~ ^[1-9][0-9]*$ ]] || { echo "Missing request length" >&2; exit 1; }
            expect+=("Isolated request=$request steps=$steps")
        fi
        min_grids=100 ;;
    llama-probe)
        : "${LLAMA_DIR:?Set LLAMA_DIR to the output directory of build-llama.sh}"
        : "${LLAMA_MODEL:?Set LLAMA_MODEL to the GGUF file in the guest image}"
        steps=0
        if [[ ${1:-} == --steps ]]; then
            if [[ ! ${2:-} =~ ^[0-9]{1,3}$ ]]; then
                echo "Expected llama-probe [--steps N] [PROMPT ...]" >&2
                exit 2
            fi
            steps=$2
            shift 2
        fi
        prompt=${*:-Once}
        if [[ $prompt == *\"* ]]; then
            echo "Use a prompt without double quotes" >&2
            exit 2
        fi
        mount_probe
        args=(capture /probe/trace /model.gguf "\"$prompt\"" "$steps" "${probe_attention[@]}")
        expect=('NVIDIA B200' 'CUDA0 model buffer size' "flash_attn    = $flash" 'tensors=')
        if (( 10#$steps > 0 )); then
            expect+=('KV replay passed')
        fi
        set -- ;;
    llama-simple|llama-cli)
        : "${LLAMA_DIR:?Set LLAMA_DIR to the output directory of build-llama.sh}"
        if (( $# == 0 )); then
            set -- 32 Once upon a time
        fi
        tokens=$1
        shift
        if [[ ! $tokens =~ ^[1-9][0-9]{0,2}$ || $tokens -gt 512 ]]; then
            echo "Expected $sample [1..512 [PROMPT ...]]" >&2
            exit 2
        fi
        model=${LLAMA_MODEL:-$LLAMA_DIR/model/stories260K.gguf}
        expect=('VMM: yes' 'CUDA0 model buffer size')
        if [[ $sample == llama-cli ]]; then
            if [[ -z ${LLAMA_MODEL:-} || -z $* || $* == *\"* ]]; then
                echo "Use a Flash Attention model and a prompt without double quotes" >&2
                exit 2
            fi
            common=(-t 1 "${cli_attention[@]}" -c 256 -n "$tokens" --no-warmup --no-conversation
                    --simple-io --temp 0 --seed 1 -p)
            host_args=("${common[@]}" "$*")
            args=(-m model.gguf -ngl 99 "${common[@]}" "\"$*\"")
            expect+=("flash_attn    = $flash" 'llama_perf_sampler_print:')
        else
            host_args=(-n "$tokens" "$@")
            args=(-m model.gguf -ngl 99 "${host_args[@]}")
            expect+=('main: decoded')
        fi
        "$LLAMA_DIR/cpu/bin/$sample" -m "$model" -ngl 0 "${host_args[@]}" \
            >"$out/cpu.txt" 2>"$out/cpu.log"
        blocks=$(sed -n 's/^print_info: n_layer *= *\([0-9]*\)$/\1/p' "$out/cpu.log")
        [[ $blocks =~ ^[0-9]+$ ]] || { echo "Missing CPU model layer count" >&2; exit 1; }
        expect+=("offloaded $((blocks+1))/$((blocks+1)) layers to GPU")
        min_grids=100
        set -- ;;
    blasShapes)
        min_grids=3
        expect=('GEMV N passed outputs=137' 'GEMV T passed outputs=67' 'Strided GEMM passed outputs=1683') ;;
    lowPrecision)
        min_grids=4
        expect=('cuBLAS FP16' 'cuBLAS BF16' 'cuBLASLt FP16' 'cuBLASLt BF16' 'Dense GEMM passed') ;;
    tensorMap)
        min_grids=4
        expect=('Packed tensor maps passed' '1D TMA boundaries and reduction passed') ;;
    cutlassPrimitives)
        min_grids=11
        expect=('CUB and CUTLASS primitives passed') ;;
    cutlassGrouped)
        min_grids=6
        expect=('Grouped FP8 MoE passed' 'products=12288 outputs=3072') ;;
    cutlassSparse)
        min_grids=8
        expect=('Sparse FP16 passed elements=32768' 'Sparse NVFP4 passed elements=32768'
                'Sparse MXFP8 x MXFP4 passed elements=32768' 'Sparse MXFP8 x MXFP6 passed elements=32768') ;;
    cutlassFmha)
        min_grids=3
        expect=('CUTLASS FMHA FP16 passed elements=16384' 'CUTLASS FMHA FP8 passed elements=16384'
                'CUTLASS FMHA causal passed elements=16384') ;;
    cutlassGen)
        min_grids=2
        expect=('GQA generation passed elements=4096') ;;
    cutlassMla)
        expect=('MLA paged attention passed elements=131072') ;;
    mxfp4Query)
        tensor_op=TC_MXF4
        expect=('MXFP4 query passed tokens=128 outputs=65536') ;;
    cutlassFp4)
        min_grids=6
        expect=('CUTLASS NVFP4 passed elements=16384' 'CUTLASS MXFP4 passed elements=16384') ;;
    flashinferDecode)
        min_grids=32
        expect=('FlashInfer paged decode passed elements=2048'
                'FlashInfer split decode passed elements=2048'
                'FlashInfer page boundary passed steps=3'
                'FlashInfer paged append and reuse passed steps=4') ;;
    cutlassGemm)
        expect=('Dense GEMM passed') ;;
    *) echo "Unknown sample $sample" >&2; exit 2 ;;
esac
if (( $# )); then
    args=("$@")
fi
# Reuse plans only with the same test image (including model, builder
# libraries and driver). A failed build must never replace a good plan.
cache_stage=
tools=$(dirname "$(realpath "$0")")/..
log="$out/serial.log"
trace="$out/gb100.log"
plan_checksums() {
    (cd "$1" && sha256sum model.plan metadata)
}
finish() {
    status=$?
    if (( status != 0 )) && [[ -n ${started:-} && -s $trace ]] && grep -q '^gb100 compute failure ' "$trace"; then
        python3 "$tools/scan.py" --extract "$out/failed-sass" --log "$trace" || true
    fi
    if [[ -n $cache_stage ]]; then
        rm -rf -- "$cache_stage"
    fi
}
trap finish EXIT
if [[ -n ${TRT_CACHE_DIR:-} && ( $sample == tensorrt || $sample == trt* ) ]]; then
    if (( ${#args[@]} )); then
        echo "TensorRT cache mode takes no extra sample arguments" >&2
        exit 2
    fi
    mkdir -p "$TRT_CACHE_DIR"
    cache_root=$(realpath "$TRT_CACHE_DIR")
    image_hash=$(sha256sum <"$initrd" | cut -d' ' -f1)
    key=$(printf '%s\n' "$sample" "$image_hash" "${devices[@]}" | sha256sum | cut -d' ' -f1)
    cache_entry="$cache_root/$sample-$key"
    if [[ -d $cache_entry ]]; then
        metadata="$cache_entry/metadata"
        if ! plan_checksums "$cache_entry" | cmp -s - "$cache_entry/SHA256SUMS" ||
           ! grep -Fxq "sample=$sample" "$metadata" ||
           ! grep -Fxq "initrd_sha256=$image_hash" "$metadata" ||
           ! grep -Fxq "GPU=${devices[1]}" "$metadata"; then
            echo "Invalid TensorRT cache entry $cache_entry" >&2
            exit 1
        fi
        devices+=(-device "virtio-9p-pci,path=$cache_entry,mount_tag=engine,readonly=on")
        args=(--load-engine)
        expect+=('TRT loading saved engine')
    else
        cache_stage=$(mktemp -d "$cache_root/.build.XXXXXXXX")
        devices+=(-device "virtio-9p-pci,path=$cache_stage,mount_tag=engine,readonly=off")
        args=(--save-engine)
        expect+=('TRT building network')
    fi
fi
case "${emu##*/}" in
    *-aarch64)
        # Let Linux set its wall clock before RM synchronizes PTIMER.
        devices+=(-device virtio-rtc-pci)
        cpu=()
        cmdline="console=ttyAMA0 earlycon" ;;
    *)
        cpu=(-cpu Nehalem,+aes,+pclmulqdq,+sha-ni)
        cmdline="console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200" ;;
esac
cmdline+=" --"
if [[ ${GB100_REBAR:-0} == 1 ]]; then
    cmdline+=" --resize-bar1"
    expect+=("AEMU_REBAR_OK")
fi
cmdline+=" $sample"
if (( ${#args[@]} )); then
    cmdline+=" ${args[*]}"
fi
opts=(-append "$cmdline")
if [[ ${DETERMINISTIC:-0} == 1 ]]; then
    opts+=(-icount shift=3,sleep=off)
fi
status=0
started=1
timeout "${TIMEOUT:-300}" "$emu" "${cpu[@]}" -m "${GUEST_RAM:-4G}" -monitor none \
    -kernel "$kernel" -initrd "$initrd" "${devices[@]}" -d "$debug" -D "$trace" \
    "${opts[@]}" </dev/null >"$log" 2>&1 || status=$?
cat "$log"
if [[ $status != 0 ]]; then
    echo "Emulator exited with status $status" >&2
    exit "$status"
fi
if [[ $sample == vectorAdd || $fault == 2 ]]; then
    # CUDA Samples 13.5 uses managed vectors and reports comparison
    # failures on stdout even when the process returns zero.
    if grep -aFq 'Unified Memory: CPU and GPU answers match' "$log"; then
        if ! grep -Eq '^gb100 QMD=41 launch .* grid=4x1x1 block=256x1x1 ' "$trace" ||
           ! grep -q '^gb100 replay ' "$trace"; then
            echo "Missing managed vectorAdd launch or replay in $trace" >&2
            exit 1
        fi
    else
        expect+=('Test PASSED')
        if ! grep -Eq '^gb100 QMD=41 launch .* grid=196x1x1 block=256x1x1 ' "$trace" ||
           [[ $(grep -Ec '^gb100 transfer .* length=200000 rows=1 ' "$trace") -ne 3 ]]; then
            echo "Missing vectorAdd launch or data copies in $trace" >&2
            exit 1
        fi
    fi
fi
# A library may select another precision or a scalar implementation.
# Check the issued instructions as well as the numerical results.
if [[ -n ${tensor_op:-} || $sample == resnet* || $sample == vit ||
      $sample == convolution || $sample == fusion ]]; then
    ops=("${tensor_op:-HMMA}")
    if [[ $sample == resnet* || $sample == vit ]]; then
        ops+=(TC_F16 TMA_LOAD TMA_STORE)
    fi
    for op in "${ops[@]}"; do
        if ! grep -Eq "^gb100 profile .* $op=[1-9]" "$trace"; then
            echo "Expected $op in GB100 trace (build with STAT=1)" >&2
            exit 1
        fi
    done
fi
if [[ $sample == fusion && $(grep -c '^gb100 profile .* tensor_macs=[1-9]' "$trace") != 1 ]]; then
    echo "Expected one Tensor Core grid for the cuDNN graph" >&2
    exit 1
fi
if [[ $sample == texture ]]; then
    for flags in 0x282 0x302; do
        if ! grep -Eq "^gb100 transfer flags=$flags .* length=148 rows=27 " "$trace"; then
            echo "Missing 37x27 CUDA array transfer with flags $flags" >&2
            exit 1
        fi
    done
fi
if [[ $sample == simpleAtomicIntrinsics ]]; then
    min_grids=$(python3 "$tools/../cuda/atomics.py" "$log")
fi
for marker in 'PCI_ID=10DE:2901' AEMU_NVIDIA_MODULES_OK "${expect[@]}" \
              "/$sample exit=0" AEMU_NVIDIA_TEST_DONE 'reboot: Power down'; do
    if ! grep -aFq "$marker" "$log"; then
        echo "Missing $marker in $log" >&2
        exit 1
    fi
done
# The Tensor Core sample prints differences but exits successfully even on
# a mismatch. Check for teardown failures after the sample's own checks too.
if grep -aEq 'mismatch i=|nvAssertFailed|GspRm(Alloc|Free) failed|Timeout waiting for HW|Missing interrupt handler|heartbeat timed out|scrubberDestruct:.*Timed out' "$log" ||
   grep -Eq '^gb100 (unsupported method|stopped channel)' "$trace"; then
    echo "Incorrect result or driver failure in $out" >&2
    exit 1
fi
if (( fault )) || [[ $sample == managed || $sample == nvidia-smi || $sample == hostAtomics ]]; then
    python3 "$tools/nvidia/check-device.py" "$out" "$sample" "${args[@]}"
fi
if [[ $sample == scan && $(grep -aFc 'Results Match' "$log") != 17 ]]; then
    echo "Not all short and large arrays matched in $log" >&2
    exit 1
fi
if [[ $sample == stories ]]; then
    steps=$(sed -n 's/^Stories260K passed steps=\([0-9]*\) .*/\1/p' "$log")
    if [[ ! $steps =~ ^[1-9][0-9]*$ || $steps -gt 512 ]] ||
       ! grep -aFq "steps=$steps logits=$((steps * 512)) " "$log"; then
        echo "Incomplete Stories260K logits in $log" >&2
        exit 1
    fi
    # Five layers of twelve kernels, final normalization and classifier.
    # The CUDA runtime may also use a kernel for the embedding copy.
    min_grids=$((steps * 62))
fi
if [[ $sample == llama-probe || $sample == inference ]]; then
    blocks=$(tr -d '\r' <"$log" | sed -n 's/^print_info: n_layer *= *\([0-9]*\)$/\1/p')
    if [[ ! $blocks =~ ^[0-9]+$ ]] ||
       ! grep -aFq "offloaded $((blocks+1))/$((blocks+1)) layers to GPU" "$log"; then
        echo "Incomplete CUDA offload" >&2
        exit 1
    fi
fi
if [[ $sample == inference ]]; then
    grep -a '^Greedy step=' "$out/cpu.log" >"$out/cpu.txt"
    tr -d '\r' <"$log" | grep -a '^Greedy step=' >"$out/gpu.txt"
    if [[ $(wc -l <"$out/gpu.txt") != "$steps" || $(wc -l <"$out/cpu.txt") != "$steps" ]]; then
        echo "Incomplete generation" >&2
        exit 1
    fi
    if (( prefill )); then
        # The auditor matches every recorded decision to the printed tokens.
        python3 "$tools/nvidia/prefill.py" "$LLAMA_MODEL" "$out/cpu.dat" "$capture/gpu.dat" \
            --kv "$kv_format" --tokens "$out/cpu.txt" "$out/gpu.txt"
    elif ! diff -u "$out/cpu.txt" "$out/gpu.txt"; then
        echo "CPU and CUDA greedy tokens differ" >&2
        exit 1
    fi
fi
if [[ $sample == llama-probe ]]; then
    for mode in compare replay; do
        "$LLAMA_DIR/cpu/bin/llama-probe" "$mode" "$capture/trace" "$LLAMA_MODEL" "$prompt" "$steps" "${probe_attention[@]}" \
            >"$out/$mode.log"
        tail -2 "$out/$mode.log"
    done
fi
if [[ $sample == llama-simple || $sample == llama-cli ]]; then
    if [[ $sample == llama-cli ]]; then
        tr -d '\r' <"$log" | awk '
            /^generate: n_ctx =/ { output=1; getline; next }
            /^llama_perf_sampler_print:/ { output=0 }
            output { print }
        ' >"$out/cuda.txt"
    else
        tr -d '\r' <"$log" | sed -n '/^<s>/,/^main: decoded /{ /^main: decoded /!p; }' >"$out/cuda.txt"
    fi
    if ! grep -aFq 'NVIDIA B200' "$log" || [[ ! -s $out/cpu.txt ]] ||
       ! cmp "$out/cpu.txt" "$out/cuda.txt"; then
        echo "llama.cpp CPU and CUDA output check failed in $out" >&2
        exit 1
    fi
fi
if [[ $sample == tile ]]; then
    if ! grep -Eq '^gb100 QMD=41 launch .* cluster=2x1x1 ' "$trace" ||
       ! grep -q '^gb100 replay ' "$trace"; then
        echo "Missing multicast or managed page replay in $trace" >&2
        exit 1
    fi
fi
if [[ $sample == cutlassMla || $sample == cutlassSparse || $sample == dependent ]] &&
   ! grep -Eq '^gb100 QMD=41 launch .* cluster=2x1x1 ' "$trace"; then
    echo "Expected paired-CTA launch for $sample in $trace" >&2
    exit 1
fi
if [[ $sample == dynamic || $sample == cdpSimpleQuicksort ]]; then
    if ! awk '
        /^gb100 device PCAS .* action=3$/ { children++ }
        /^gb100 queue / { split($NF, a, "="); serviced += a[2] }
        END { exit !(children && serviced == children) }
    ' "$trace"; then
        echo "Incomplete child submissions or completion queue service in $trace" >&2
        exit 1
    fi
fi
if [[ ( $sample == deviceGraph || $sample == conditional ) && $(grep -ac '^gb100 device PCAS ' "$trace") -lt 4 ]]; then
    echo "Expected at least four device graph submissions in $trace" >&2
    exit 1
fi
if [[ $sample == lowPrecision || $sample == cutlassGemm ]]; then
    if [[ $(grep -ac 'Dense GEMM passed' "$log") -ne $min_grids ]] ||
       ! grep -Eq '^gb100 QMD=41 launch .* cluster=2x1x1 ' "$trace"; then
        echo "Expected paired-CTA GEMM launches and CPU verification" >&2
        exit 1
    fi
fi
if [[ $sample == vmGraph && $fault == 0 ]]; then
    if ! grep -Eq '^gb100 page fault .*access=2 ' "$trace" ||
       ! grep -Eq '^gb100 page fault .*access=0 ' "$trace" ||
       [[ $(grep -c '^gb100 replay ' "$trace") -lt 2 ]]; then
        echo "Missing managed atomic or async copy replay in $trace" >&2
        exit 1
    fi
fi
if (( fault == 2 )); then
    address=$(tr -d '\r' <"$log" | sed -n 's/^Access fault returned [0-9]* at //p')
    if [[ ! $address =~ ^0x[0-9a-f]+$ ]] || ! grep -Fq "xid=31 addr=$address " "$trace" ||
       ! grep -Eq "^gb100 cancel .* addr=$address$" "$trace"; then
        echo "Missing MMU fault at $address" >&2
        exit 1
    fi
fi
if ! awk -v min="$min_grids" -v error="$fault" '
    BEGIN { expected = (error != 0) }
    /^gb100 QMD=41 launch / { launches++ }
    /^gb100 grid / { grids++ }
    /^gb100 grid .* steps=[1-9][0-9]* status=2 error=0 / { ok++ }
    /^gb100 grid .* status=4 / && index($0, " error=" error " ") { errors++ }
    /^gb100 fault channel=/ { faults++ }
    END { exit !(launches >= min && launches == grids && grids == ok + expected &&
                 errors + 0 == expected && faults + 0 == expected) }
' "$trace"; then
    echo "Missing or failed GPU submissions in $trace" >&2
    exit 1
fi

# Performance checks only run after output and submission checks have passed.
if (( min_grids )) && [[ -n ${GB100_BASELINE:-}${GB100_SAVE_PROFILE:-}${GB100_MAX_SLOWDOWN:-} ]]; then
    profile=()
    if [[ -n ${GB100_BASELINE:-} ]]; then
        profile+=(--baseline "$GB100_BASELINE")
    fi
    if [[ -n ${GB100_MAX_SLOWDOWN:-} ]]; then
        profile+=(--max-slowdown "$GB100_MAX_SLOWDOWN")
    fi
    if [[ -n ${GB100_SAVE_PROFILE:-} ]]; then
        profile+=(--save "$GB100_SAVE_PROFILE")
    fi
    python3 "$tools/profile.py" "$trace" "${profile[@]}"
fi
if [[ -n $cache_stage ]]; then
    [[ -s $cache_stage/model.plan ]]
    {
        printf 'sample=%s\ninitrd_sha256=%s\nGPU=%s\n' "$sample" "$image_hash" "${devices[1]}"
        grep -a '^TRT runtime=' "$log" | tr -d '\r'
    } >"$cache_stage/metadata"
    plan_checksums "$cache_stage" >"$cache_stage/SHA256SUMS"
    mv -T "$cache_stage" "$cache_entry"
    cache_stage=
fi

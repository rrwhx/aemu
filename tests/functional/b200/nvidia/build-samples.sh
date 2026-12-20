#!/usr/bin/env bash
# Build optional workloads from a CUDA Samples checkout. Keep
# workload-size changes in the output tree, away from the original sources.
set -euo pipefail
if (( $# < 3 )); then
    echo "usage: $0 CUDA_SAMPLES OUTPUT_DIR SAMPLE..." >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
repo=$(realpath "$1")
tree="$repo/Samples"
[[ -d $tree ]] || tree="$repo/cpp"
out=$(realpath -m "$2")
shift 2
cuda=${CUDA_HOME:-$(dirname "$(dirname "$(realpath "$(command -v nvcc)")")")}
lib=$cuda/lib64
[[ -d $lib ]] || lib=$cuda/lib
lib=${CUDA_LIB_DIR:-$lib}
mkdir -p "$out"/{bin,obj,tmp}
export TMPDIR="$out/tmp"
for name in "$@"; do
    case "$name" in
        vectorAdd|matrixMul|simpleAtomicIntrinsics|simpleStreams) dir=0_Introduction ;;
        deviceQuery|deviceQueryDrv) dir=1_Utilities ;;
        reduction|scan) dir=2_Concepts_and_Techniques ;;
        cudaTensorCoreGemm|cdpSimpleQuicksort) dir=3_CUDA_Features ;;
        matrixMulCUBLAS) dir=4_CUDA_Libraries ;;
        transpose) dir=6_Performance ;;
        cutlassGemm|cutlassFmha|cutlassFp4|cutlassGen|cutlassMla|cutlassGrouped|cutlassSparse|cutlassPrimitives|\
        operations|transformer|clients|managed|hostAtomics|vmGraph|tile|tensorMap|peer|blasShapes|lowPrecision|flashinferDecode|\
        mxfp4|mxfp4Query|\
        stories|blackwell|dependent|deviceGraph|dynamic|conditional|cooperative|fft|sparse|convolution|fusion|\
        mnist|resnet18|resnet50|vit|tensorrt|trtConv|trtMnist|trtResNet18|trtVit|trtInt8|trtFp8|trtNvfp4|texture|precision) dir=local ;;
        *) echo "Unknown workload $name" >&2; exit 2 ;;
    esac
    if [[ $dir == local ]]; then
        sample=$here
        sources=("$sample/$name.cu" "$sample/$name.cpp")
    else
        sample="$tree/$dir/$name"
        sources=("$sample"/*.cu "$sample"/*.cpp)
    fi
    if [[ ! -d $sample ]]; then
        echo "Missing sample directory $sample" >&2
        exit 1
    fi
    work="$out/obj/$name"
    mkdir -p "$work"
    flags=(-std=c++17 -O2 -I"$repo/Common" -I"$cuda/include")
    nvflags=()
    target="$out/bin/$name"
    # CUDA 13 also checks a portable compute_100 image for -arch=sm_100a.
    # Gather4 and scatter4 require the architecture-specific target.
    arch=-arch=sm_100a
    if [[ $name == tile || $name == blackwell || $name == mxfp4* ]]; then
        arch=-gencode=arch=compute_100a,code=sm_100a
    fi
    libs=(-L"$lib" -lcudart -ldl -pthread)
    if [[ $name == deviceGraph || $name == dynamic || $name == conditional || $name == cdpSimpleQuicksort ]]; then
        # Device-side launches need the CUDA device link step.
        "$cuda/bin/nvcc" "${flags[@]}" "$arch" -rdc=true --cudart=shared \
            "$sample/$name.cu" -L"$lib" -o "$out/bin/$name"
        continue
    fi
    if [[ $name == stories ]]; then
        : "${STORIES_DIR:?Set STORIES_DIR to the output directory of fetch-stories.sh}"
        (cd "$STORIES_DIR" && sha256sum -c "$here/stories.sha256")
        sources+=("$here/stories.c")
    fi
    if [[ $name == blackwell ]]; then
        python3 "$here/../blackwell.py" --assemble-only --ptxas "$cuda/bin/ptxas" --output "$out/bin"
    fi
    case "$name" in
        deviceQueryDrv|blackwell|clients|vmGraph|tile|tensorMap|cutlassGemm)
            libs+=(-L"${CUDA_DRIVER_LIB_DIR:-$lib/stubs}" -lcuda) ;;
    esac
    if [[ $name == matrixMulCUBLAS || $name == lowPrecision || $name == blasShapes ||
          $name == mnist || $name == resnet* || $name == vit ]]; then
        include=${CUBLAS_INCLUDE:-$cuda/include}
        major=$(awk '$2 == "CUBLAS_VER_MAJOR" {print $3; exit}' "$include/cublas_api.h")
        [[ $major =~ ^[0-9]+$ ]] || { echo "Missing cuBLAS major version in $include" >&2; exit 1; }
        flags+=(-I"$include" -I"$cuda/include/cccl")
        libs+=(-L"${CUBLAS_LIB_DIR:-$lib}" -l:libcublas.so."$major")
        if [[ $name == lowPrecision ]]; then
            libs+=(-l:libcublasLt.so."$major")
        fi
    fi
    onnx=false
    if [[ $name == mnist || $name == trtMnist ]]; then
        python3 "$here/fetch-mnist.py" "$work"
        flags+=(-I"$work")
        if [[ $name == trtMnist ]]; then
            onnx=true
            cp "$work/mnist-12.onnx" "$out/bin/"
        fi
    elif [[ $name == trtResNet18 || $name == trtVit || $name == trtInt8 || $name == trtFp8 ]]; then
        onnx=true
        sources=("$here/trtVision.cpp")
        case "$name" in
            trtInt8|trtFp8) python3 "$here/quant-attention.py" "$out/bin/$name" ;;
            trtResNet18) python3 "$here/fetch-resnet.py" "$work" --onnx "$out/bin/$name" ;;
            trtVit) python3 "$here/fetch-vit.py" "$work" --onnx "$out/bin/$name" ;;
        esac
    elif [[ $name == vit || $name == resnet* ]]; then
        if [[ $name == vit ]]; then
            python3 "$here/fetch-vit.py" "$work"
        else
            depth=${name#resnet}
            sources=("$here/resnet.cpp")
            flags+=("-DRESNET_DEPTH=$depth")
            python3 "$here/fetch-resnet.py" "$work" --depth "$depth"
        fi
        mv -fT "$work/$name.bin" "$out/bin/$name.bin"
    fi
    if [[ $name == tensorrt || $name == trt* ]]; then
        flags+=(-isystem "${TENSORRT_INCLUDE:-$cuda/include}")
        libs+=(-L"${TENSORRT_LIB_DIR:-$lib}" -l:libnvinfer.so.10)
        if $onnx; then
            flags+=(-isystem "${NVONNXPARSER_INCLUDE:-${TENSORRT_INCLUDE:-$cuda/include}}")
            libs+=(-L"${NVONNXPARSER_LIB_DIR:-${TENSORRT_LIB_DIR:-$lib}}" -l:libnvonnxparser.so.10)
        fi
    fi
    if [[ $name == convolution || $name == fusion || $name == mnist || $name == resnet* ]]; then
        flags+=(-I"${CUDNN_INCLUDE:-$cuda/include}")
        libs+=(-L"${CUDNN_LIB_DIR:-$lib}" -l:libcudnn.so.9)
    elif [[ $name == fft ]]; then
        flags+=(-I"${CUFFT_INCLUDE:-$cuda/include}")
        libs+=(-L"${CUFFT_LIB_DIR:-$lib}" -l:libcufft.so.11)
    elif [[ $name == sparse ]]; then
        flags+=(-I"${CUSPARSELT_INCLUDE:-$cuda/include}" -I"${CUSPARSE_INCLUDE:-$cuda/include}")
        libs+=(-L"${CUSPARSELT_LIB_DIR:-$lib}" -l:libcusparseLt.so.0)
    fi
    if [[ $name == cutlass* || $name == mxfp4* ]]; then
        : "${CUTLASS_ROOT:?Set CUTLASS_ROOT to the CUTLASS 3.9.2 source directory}"
        nvflags+=(--expt-relaxed-constexpr -I"$CUTLASS_ROOT/include" -I"$CUTLASS_ROOT/tools/util/include")
        if [[ $name == cutlassFmha || $name == cutlassGen || $name == cutlassMla ]]; then
            flags+=(-I"$CUTLASS_ROOT/examples/77_blackwell_fmha" -I"$CUTLASS_ROOT/examples/common")
        fi
    fi
    if [[ $name == mxfp4 ]]; then
        sources=("$here/mxfp4.cu" "$here/mxfp4_ops.cu")
        nvflags+=(-Xcompiler=-fPIC)
        libs+=(-shared)
        target="$out/bin/libmxfp4.so"
    elif [[ $name == mxfp4Query ]]; then
        sources=("$here/mxfp4.cu" "$here/mxfp4Query.cpp")
    fi
    if [[ $name == flashinferDecode ]]; then
        : "${FLASHINFER_ROOT:?Set FLASHINFER_ROOT to the FlashInfer 0.2.5 source directory}"
        flags+=(--expt-relaxed-constexpr -I"$FLASHINFER_ROOT/include")
    fi
    if [[ $name == cudaTensorCoreGemm ]]; then
        flags+=(-DCPU_DEBUG=1)
    fi
    objects=()
    for source in "${sources[@]}"; do
        [[ -f $source ]] || continue
        unit=$(basename "$source")
        # These three samples have no command line size option.
        edits=()
        case "$name/$unit" in
            simpleStreams/simpleStreams.cu)
                edits=(-e 's/int n = 16 \* 1024 \* 1024;/int n = 64 * 1024;/') ;;
            scan/main.cpp)
                edits=(-e 's/const uint N = 13 \* 1048576 \/ 2;/const uint N = 262144;/'
                       -e 's/const int iCycles = 100;/const int iCycles = 1;/') ;;
            cudaTensorCoreGemm/cudaTensorCoreGemm.cu)
                edits=(-e 's/^#define \([MNK]\)_TILES 256$/#define \1_TILES 16/') ;;
        esac
        if [[ ${FULL_SIZE:-0} != 1 && ${#edits[@]} != 0 ]]; then
            sed "${edits[@]}" "$source" >"$work/$unit"
            if cmp -s "$source" "$work/$unit"; then
                echo "Expected sample size constants in $source" >&2
                exit 1
            fi
            source="$work/$unit"
        fi
        obj="$work/$unit.o"
        if [[ $source == *.cu ]]; then
            "$cuda/bin/nvcc" "${flags[@]}" "${nvflags[@]}" -I"$sample" "$arch" -c "$source" -o "$obj"
        elif [[ $source == *.c ]]; then
            "${CC:-cc}" -O2 -I"$STORIES_DIR" -c "$source" -o "$obj"
        else
            "${CXX:-g++}" "${flags[@]}" -I"$sample" -c "$source" -o "$obj"
        fi
        objects+=("$obj")
    done
    "${CXX:-g++}" -o "$target" "${objects[@]}" "${libs[@]}"
done

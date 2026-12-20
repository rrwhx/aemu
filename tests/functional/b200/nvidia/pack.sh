#!/usr/bin/env bash
# Build a Linux initrd with the vendor's modules, firmware, CUDA user
# libraries and separately built sample executables.
set -euo pipefail
if (( $# < 8 )); then
    echo "usage: $0 KBUILD NVIDIA_MODULE_DIR NVIDIA_ROOT CUDA_LIB_DIR VECTOR_ADD DEVICE_QUERY_DRV DEVICE_QUERY OUTPUT.cpio [SAMPLE ...]" >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
gen=$(realpath "$1/usr/gen_init_cpio")
modules=$(realpath "$2")
root=$(realpath "$3")
cuda=$(realpath "$4")
if [[ -n ${STORIES_DIR:-} ]]; then
    STORIES_DIR=$(realpath "$STORIES_DIR")
fi
if [[ -n ${LLAMA_MODEL:-} ]]; then
    LLAMA_MODEL=$(realpath "$LLAMA_MODEL")
fi
if [[ -n ${LLAMA_DIR:-} ]]; then
    LLAMA_DIR=$(realpath "$LLAMA_DIR")
fi
sample=$(realpath "$5")
query=$(realpath "$6")
runtime=$(realpath "$7")
out=$(realpath -m "$8")
shift 8
extras=()
for file in "$@"; do
    extras+=("$(realpath "$file")")
done
cc=${CC:-${CROSS_COMPILE:-}gcc}
target=$("$cc" -dumpmachine)
arch=${target%%-*}
guestlib=/lib/$arch-linux-gnu
if [[ $arch != "$(uname -m)" ]]; then
    # Use AEMU linux-user and the target dynamic linker for a cross build.
    emulator=$(realpath -e "${AEMU_USER:-build/aemu-$arch}")
    loader=$(realpath -e "$("$cc" -print-file-name="ld-linux-$arch.so.1")")
fi
mkdir -p "$(dirname "$out")"
tmp=$(mktemp -d "$(dirname "$out")/.gb100.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR=$tmp
cd "$tmp"

version=$(modinfo -F version "$modules/nvidia.ko")
if [[ $version != 580.196.11 && ! -f $here/packages-$version.sha256 ]]; then
    echo "Untested GSP protocol version: $version" >&2
fi
driver="$root/usr$guestlib/libcuda.so.$version"
for name in nvidia.ko nvidia-uvm.ko; do
    ln -s "$modules/$name" "$name"
done
ln -s "$driver" driver
ln -s "$sample" vectorAdd
ln -s "$query" deviceQueryDrv
ln -s "$runtime" deviceQuery
"$cc" -O2 -Wall -Werror "$here/init.c" -o init
"$cc" -O2 -Wall -Werror -I"${CUDA_INCLUDE:-$cuda/../include}" "$here/driver.c" "$driver" -o probe
cat >cpio.list <<EOI
dir /dev 0755 0 0
dir /dev/char 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /tmp 01777 0 0
dir /lib 0755 0 0
dir /lib64 0755 0 0
dir $guestlib 0755 0 0
dir /lib/firmware 0755 0 0
dir /lib/firmware/nvidia 0755 0 0
dir /lib/firmware/nvidia/$version 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0755 0 0
file /vectorAdd vectorAdd 0755 0 0
file /deviceQueryDrv deviceQueryDrv 0755 0 0
file /deviceQuery deviceQuery 0755 0 0
file /driver probe 0755 0 0
file /nvidia.ko nvidia.ko 0644 0 0
file /nvidia-uvm.ko nvidia-uvm.ko 0644 0 0
file $guestlib/libcuda.so.1 driver 0755 0 0
EOI
# R620 splits the GA10x firmware into GSP and microcode images.
# Include the files requested by the module for this GPU family.
firmware=$(modinfo -F firmware "$modules/nvidia.ko")
while IFS= read -r file; do
    [[ $file == nvidia/"$version"/*_ga10x.bin ]] || continue
    name=${file##*/}
    image=$(realpath -e "$root/lib/firmware/$file")
    ln -s "$image" "$name"
    echo "file /lib/firmware/$file $name 0644 0 0" >>cpio.list
done <<<"$firmware"
[[ -f gsp_ga10x.bin ]] || { echo "Missing GA10x GSP firmware for $version" >&2; exit 1; }
bins=(./vectorAdd ./deviceQuery ./deviceQueryDrv ./driver ./probe ./init)
builder=()
for path in "${extras[@]}"; do
    name=$(basename "$path")
    [[ $name =~ ^[a-zA-Z][a-zA-Z0-9_-]*$ && -x $path ]] || exit 2
    ln -s "$path" "$name"
    echo "file /$name $name 0755 0 0" >>cpio.list
    bins+=("./$name")
    case $name in
        resnet18|resnet50|vit|mxfp4Query) files=("$name.bin") ;;
        trtResNet18|trtVit|trtInt8|trtFp8) files=("$name.bin" "$name.onnx") ;;
        trtMnist) files=(mnist-12.onnx) ;;
        *) files=() ;;
    esac
    for file in "${files[@]}"; do
        echo "file /$file $(dirname "$path")/$file 0644 0 0" >>cpio.list
    done
    if [[ ( $name == tensorrt || $name == trt* ) && ${#builder[@]} == 0 ]]; then
        # TensorRT opens its architecture-specific builder with dlopen.
        builder=("${TENSORRT_LIB_DIR:-$cuda}"/libnvinfer_builder_resource_sm100.so.*)
        if [[ ${#builder[@]} != 1 || ! -f ${builder[0]} ]]; then
            echo "Expected one TensorRT SM100 builder resource library" >&2
            exit 1
        fi
        echo "file $guestlib/${builder[0]##*/} ${builder[0]} 0755 0 0" >>cpio.list
        bins+=("${builder[0]}")
    fi
    if [[ ( $name == convolution || $name == fusion || $name == mnist || $name == resnet18 || $name == resnet50 ) && ! -e libcudnn_adv.so.9 ]]; then
        # cuDNN opens its individual engines at runtime. Ask ldd for
        # the dependencies of those engines as well as the executable.
        for soname in libcudnn_{adv,cnn,engines_precompiled,engines_runtime_compiled,graph,heuristic,ops}.so.9 \
                      libnvrtc.so.12 libnvrtc-builtins.so.12.8 libcublas.so.12 libcublasLt.so.12 \
                      libnvidia-ptxjitcompiler.so.1 libnvidia-nvvm.so.4; do
            case $soname in
                libcudnn*) dir=${CUDNN_LIB_DIR:-$cuda} ;;
                libcublas*) dir=${CUBLAS_LIB_DIR:-$cuda} ;;
                libnvrtc*) dir=${NVRTC_LIB_DIR:-$cuda} ;;
                *) dir=$(dirname "$driver") ;;
            esac
            ln -s "$(realpath -e "$dir/$soname")" "$soname"
            bins+=("./$soname")
            echo "file $guestlib/$soname $soname 0755 0 0" >>cpio.list
        done
    elif [[ $name == blackwell ]]; then
        for data in attention.cubin attention.in attention.ref; do
            ln -s "$(dirname "$path")/$data" "$data"
            echo "file /$data $data 0644 0 0" >>cpio.list
        done
    elif [[ $name == stories ]]; then
        : "${STORIES_DIR:?Set STORIES_DIR to the output directory of fetch-stories.sh}"
        (cd "$STORIES_DIR" && sha256sum -c "$here/stories.sha256")
        for data in stories260K.bin tok512.bin LICENSE; do
            ln -s "$STORIES_DIR/$data" "$data"
            echo "file /$data $data 0644 0 0" >>cpio.list
        done
    elif [[ ( $name == llama-simple || $name == llama-cli || $name == llama-probe ||
              $name == inference ) && ! -e llama-license ]]; then
        : "${LLAMA_DIR:?Set LLAMA_DIR to the output directory of build-llama.sh}"
        manifest=llama.sha256
        if [[ $name == inference ]]; then
            manifest=inference.sha256
            : "${LLAMA_MODEL:?Set LLAMA_MODEL to a verified GGUF file}"
            if [[ ${LLAMA_MODEL##*/} == smolvlm.gguf ]]; then
                echo "file /vision.gguf $LLAMA_DIR/model/smolvlm-vision.gguf 0644 0 0" >>cpio.list
                echo "file /dog.jpg $LLAMA_DIR/model/dog.jpg 0644 0 0" >>cpio.list
            fi
        fi
        (cd "$LLAMA_DIR" && sha256sum -c "$here/$manifest")
        ln -s "${LLAMA_MODEL:-$LLAMA_DIR/model/stories260K.gguf}" model.gguf
        ln -s "$LLAMA_DIR/src/LICENSE" llama-license
        echo "file /model.gguf model.gguf 0644 0 0" >>cpio.list
        echo "file /llama-license llama-license 0644 0 0" >>cpio.list
    fi
done
# A clients run queries both processes through the matching NVML tools.
# nvidia-smi loads libnvidia-ml at runtime, so ldd alone misses it.
if [[ -e clients && ! -e nvidia-smi ]]; then
    ln -s "$(realpath -e "$root/usr/bin/nvidia-smi")" nvidia-smi
    bins+=(./nvidia-smi)
    echo "file /nvidia-smi nvidia-smi 0755 0 0" >>cpio.list
fi
if [[ -e nvidia-smi ]]; then
    ln -s "$(realpath -e "$(dirname "$driver")/libnvidia-ml.so.$version")" libnvidia-ml.so.1
    bins+=(./libnvidia-ml.so.1)
    echo "file $guestlib/libnvidia-ml.so.1 libnvidia-ml.so.1 0755 0 0" >>cpio.list
fi
libpath="$cuda:$(dirname "$driver")${CUBLAS_LIB_DIR:+:$CUBLAS_LIB_DIR}"
libpath+="${CUFFT_LIB_DIR:+:$CUFFT_LIB_DIR}${CUSPARSELT_LIB_DIR:+:$CUSPARSELT_LIB_DIR}"
libpath+="${CUDNN_LIB_DIR:+:$CUDNN_LIB_DIR}${NVRTC_LIB_DIR:+:$NVRTC_LIB_DIR}"
libpath+="${TENSORRT_LIB_DIR:+:$TENSORRT_LIB_DIR}${NVONNXPARSER_LIB_DIR:+:$NVONNXPARSER_LIB_DIR}"
export LC_ALL=C
if [[ $arch != "$(uname -m)" ]]; then
    echo "file /lib/${loader##*/} $loader 0755 0 0" >>cpio.list
    for bin in "${bins[@]}"; do
        "$emulator" -monitor none "$loader" --library-path "$libpath:$(dirname "$loader")" \
            --list "$bin" 2>loader.log || { cat loader.log >&2; exit 1; }
    done >libs
else
    LD_LIBRARY_PATH="$libpath" ldd "${bins[@]}" >libs
fi
if grep -q 'not found' libs || ! grep -q 'libcudart.so' libs; then
    echo "Expected a dynamically linked CUDA sample and all dependencies" >&2
    cat libs >&2
    exit 1
fi
awk -v dir="$guestlib" '$2 == "=>" && $1 !~ /^\// && $1 != "libcuda.so.1" {
         print "file", dir "/" $1, $3, "0755 0 0"
     }
     $1 ~ /^\/lib64/ { print "file", $1, $1, "0755 0 0" }' libs | sort -u >deps
awk 'NR == FNR { known[$2] = 1; next } !known[$2]' cpio.list deps >extra
cat extra >>cpio.list
"$gen" cpio.list >guest.cpio
mv -fT guest.cpio "$out"

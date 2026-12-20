#!/usr/bin/env bash
# Package a native x86-64 Linux KFD probe and its shared libraries.
set -euo pipefail

if [[ $# != 3 && $# != 4 ]]; then
    echo "usage: $0 KERNEL_BUILD HSAKMT_PREFIX INITRD_FILE [AMDGPU_FIRMWARE_DIR]" >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
gen=$(realpath "$1/usr/gen_init_cpio")
prefix=$(realpath "$2")
archive=$(realpath -m "$3")
firmware=
if [[ $# == 4 ]]; then
    firmware=$(realpath "$4")
fi
library_dir() {
    local lib
    for lib in "$1"/{lib/x86_64-linux-gnu,lib64,lib}; do
        if [[ -f $lib/$2.so ]]; then
            echo "$lib"
            return
        fi
    done
    echo "need $2 and its development files in $1" >&2
    return 1
}

driver=
drm=
rocr=
hip=
if [[ -n ${ROCR_PREFIX:-} ]]; then
    rocr=$(realpath "$ROCR_PREFIX")
fi
if [[ -n ${HIP_PREFIX:-} ]]; then
    if [[ ${GEMM_TEST:-0} != 1 || -z $rocr ]]; then
        echo "HIP_PREFIX requires GEMM_TEST=1 and ROCR_PREFIX" >&2
        exit 2
    fi
    hip=$(realpath "$HIP_PREFIX")
fi
lib=$(library_dir "$prefix" libhsakmt)
if [[ -n ${DRM_PREFIX:-} ]]; then
    drm=$(realpath "$DRM_PREFIX")
    driver=$(library_dir "$drm" libdrm_amdgpu)
fi

dest=$(dirname "$archive")
mkdir -p "$dest"
tmp=$(mktemp -d "$dest/.kfd.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR=$tmp LC_ALL=C
cd "$tmp"
ln -s "$lib" rocm
path=rocm
args=("$here/kfd.c" -I"$prefix/include" -Lrocm -lhsakmt)
if [[ -n $driver ]]; then
    ln -s "$driver" driver
    path=driver:rocm
    args+=(-DWITH_LIBDRM "$here/drm.c" -I"$drm/include/libdrm" -Ldriver -ldrm_amdgpu)
fi
cc=("${CC:-cc}" -m64 -O2 -Wall -Wextra)
programs=(./init)
modules=()
if [[ ${GEMM_TEST:-0} == 1 ]]; then
    "$here/code-object.sh" "$tmp"
    args+=(-DWITH_QUEUE "$here/queue.c")
fi
if [[ -n $rocr ]]; then
    ln -s "$(library_dir "$rocr" libhsa-runtime64)" runtime
    ln -s "$rocr/bin/rocminfo" rocminfo
    path=runtime:$path
    programs+=(./rocminfo)
    args+=(-DWITH_ROCR)
    if [[ ${GEMM_TEST:-0} == 1 ]]; then
        "${cc[@]}" -I"$rocr/include" "$here/rocr.c" -Lruntime -lhsa-runtime64 \
            -Wl,-rpath-link,"$path" -o rocr
        programs+=(./rocr)
    fi
fi
if [[ -n $hip ]]; then
    ln -s "$(library_dir "$hip" libamdhip64)" hiplib
    path=hiplib:$path
    # HIP 7 opens the code object manager with dlopen. Collect its
    # dependencies (including LLVM) along with the executable's.
    if [[ ! -f hiplib/libamd_comgr.so.3 ]]; then
        echo "need libamd_comgr.so.3 alongside libamdhip64 in $hip" >&2
        exit 1
    fi
    "${cc[@]}" -D__HIP_PLATFORM_AMD__ -I"$hip/include" -I"$rocr/include" \
        "$here/hip.c" -Lhiplib -lamdhip64 -Wl,-rpath-link,"$path" -o hip
    programs+=(./hip)
    modules+=(hiplib/libamd_comgr.so.3)
    args+=(-DWITH_HIP)
fi
"${cc[@]}" -I"$here/../../../include" \
    "${args[@]}" -Wl,-rpath-link,"$path" -o init

cat >initramfs.list <<'END'
dir /dev 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /tmp 1777 0 0
dir /lib 0755 0 0
dir /lib64 0755 0 0
nod /dev/console 0600 0 0 c 5 1
END
for program in "${programs[@]}"; do
    echo "file /${program#./} $program 0755 0 0" >>initramfs.list
done
if [[ ${GEMM_TEST:-0} == 1 ]]; then
    echo 'file /gemm.hsaco gemm.hsaco 0444 0 0' >>initramfs.list
fi
# Keep the ELF interpreter at its original path. Package each DSO once.
LD_LIBRARY_PATH=$path ldd "${programs[@]}" "${modules[@]}" >links
if grep -q 'not found' links; then
    cat links >&2
    exit 1
fi
# Several requested prefixes can share one directory (for example /usr).
# Check the loaded soname against the file in the requested directory.
check_library() {
    local resolved
    resolved=$(awk -v name="$1.so" '$2 == "=>" && index($1, name) == 1 {print $3; exit}' links)
    if [[ -z $resolved || ! $resolved -ef $2/${resolved##*/} ]]; then
        echo "expected $1 from $2, found ${resolved:-nothing}" >&2
        exit 1
    fi
}
check_library libhsakmt rocm
[[ -z $driver ]] || check_library libdrm_amdgpu driver
[[ -z $rocr ]] || check_library libhsa-runtime64 runtime
[[ -z $hip ]] || check_library libamdhip64 hiplib
for module in "${modules[@]}"; do
    if ! grep -Fq "${module##*/} => " links; then
        echo "file /lib/${module##*/} $module 0755 0 0" >>initramfs.list
    fi
done
awk '$2 == "=>" && !seen[$1]++ {print "file /lib/" $1, $3, "0755 0 0"}
     $1 == "/lib64/ld-linux-x86-64.so.2" && !seen[$1]++ {print "file", $1, $1, "0755 0 0"}' \
    links >>initramfs.list
grep -q '^file /lib64/ld-linux-x86-64.so.2 ' initramfs.list

ids=${drm:-/usr}/share/libdrm/amdgpu.ids
if [[ -f $ids ]]; then
    ln -s "$ids" amdgpu.ids
    cat >>initramfs.list <<'END'
dir /usr 0755 0 0
dir /usr/share 0755 0 0
dir /usr/share/libdrm 0755 0 0
file /usr/share/libdrm/amdgpu.ids amdgpu.ids 0644 0 0
END
fi
if [[ -n $firmware ]]; then
    printf '%s\n' 'dir /lib/firmware 0755 0 0' \
        'dir /lib/firmware/amdgpu 0755 0 0' >>initramfs.list
    for name in psp_13_0_6_{sos,ta}.bin smu_13_0_6.bin \
                gc_9_4_3_{rlc,mec,sjt_mec}.bin sdma_4_4_2.bin vcn_4_0_3.bin; do
        path=$firmware/$name
        if [[ -f $path ]]; then
            ln -s "$path" "$name"
        elif [[ -f $path.zst ]]; then
            zstd -dc "$path.zst" >"$name"
        elif [[ -f $path.xz ]]; then
            xz -dc "$path.xz" >"$name"
        else
            echo "missing firmware $path" >&2
            exit 1
        fi
        echo "file /lib/firmware/amdgpu/$name $name 0644 0 0" >>initramfs.list
    done
fi
"$gen" -t 0 initramfs.list >initrd.cpio
mv -fT -- initrd.cpio "$archive"

# A kernel can include several drivers, but each boot uses one PID 1.
# Keep the fixture names shared by build.sh, initrd.sh and run.sh.
fixtures=()
if [[ ${RTC_TEST:-0} == 1 || ${VIRTIO_TEST:-0} == 1 || ${VIRTIO_PCI_TEST:-0} == 1 ]]; then
    fixtures+=(virtio)
fi
for name in nvme ethosu wormhole mi300x kfd b200; do
    flag="${name^^}_TEST"
    if [[ ${!flag:-0} == 1 ]]; then
        fixtures+=("$name")
    fi
done

boot_fixture() {
    if (( ${#fixtures[@]} > 1 )); then
        echo "Choose one guest per invocation (selected: ${fixtures[*]})" >&2
        return 2
    fi
    echo "${fixtures[0]:-initrd}"
}

#!/bin/bash
pkill -9 -f "[q]emu-system" 2>/dev/null; sleep 2
ip link del tapviogpu 2>/dev/null
ip tuntap add mode tap tapviogpu 2>/dev/null; ip link set tapviogpu up; ip link set tapviogpu master virbr0 2>/dev/null
rm -f /root/viogpu3d-vm.pid /root/viogpu3d-serial.log /root/viogpu3d-vm.log
qemu-system-x86_64 -machine pc-q35-10.2 -accel kvm \
  -cpu host \
  -m 8192 -smp 8 -no-user-config -nodefaults \
  -rtc base=localtime,driftfix=slew -global kvm-pit.lost_tick_policy=delay -boot strict=on \
  -display egl-headless -device virtio-vga-gl -vnc 0.0.0.0:1 \
  -device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0 -device usb-kbd,bus=xhci.0 \
  -drive file=/data/vms/win7/win7-boot.qcow2,format=qcow2,if=none,id=disk0 \
  -device ide-hd,drive=disk0,bus=ide.0,bootindex=1 \
  -netdev tap,id=n0,ifname=tapviogpu,script=no,downscript=no \
  -device e1000,netdev=n0,mac=52:54:00:12:34:56 \
  -serial file:/root/viogpu3d-serial.log \
  -monitor unix:/root/qmp.sock,server,nowait \
  > /root/viogpu3d-vm.log 2>&1 &
echo $! > /root/viogpu3d-vm.pid
echo "LAUNCHED pid=$(cat /root/viogpu3d-vm.pid)"
#!/usr/bin/env bash
# Zero-Brick Ubuntu 24.04 ARM64 microSD Image Builder for Xiaomi Mi A1 (tissot)
# Creates a standalone GPT image (256 MiB FAT32 ESP + ext4 ubuntu-tissot rootfs)
# that boots directly from edk2-tissot UEFI without EVER touching internal eMMC/Android.
set -euo pipefail

OUT_IMG="${1:-ubuntu-24.04-tissot-sdcard.img}"
IMG_SIZE_MB="${IMG_SIZE_MB:-3584}"
ESP_SIZE_MB=256

PMOS_MIRROR="https://mirror.postmarketos.org/postmarketos/master/aarch64"
KERNEL_APK="linux-postmarketos-qcom-msm8953-7.1.3-r2.apk"
FW_APK="firmware-qcom-msm8953-5-r0.apk"
UBUNTU_BASE_DIR="https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release"
UBUNTU_BASE_FILE="$(curl -fsSL "$UBUNTU_BASE_DIR/" | grep -oE 'ubuntu-base-24\.04\.[0-9]+-base-arm64\.tar\.gz' | sort -V | tail -n 1)"
UBUNTU_BASE_URL="${UBUNTU_BASE_DIR}/${UBUNTU_BASE_FILE:-ubuntu-base-24.04.5-base-arm64.tar.gz}"

WORKDIR="$(mktemp -d /tmp/tissot-ubuntu.XXXXXX)"
trap 'sudo umount -R "$WORKDIR/mnt" 2>/dev/null || true; [ -n "${LOOP:-}" ] && sudo losetup -d "$LOOP" 2>/dev/null || true; rm -rf "$WORKDIR"' EXIT

echo "[1/6] Downloading mainline MSM8953 kernel, firmware & Ubuntu 24.04 ARM64 base..."
curl -fL "$PMOS_MIRROR/$KERNEL_APK" -o "$WORKDIR/$KERNEL_APK"
curl -fL "$PMOS_MIRROR/$FW_APK" -o "$WORKDIR/$FW_APK"
curl -fL "$UBUNTU_BASE_URL" -o "$WORKDIR/ubuntu-base.tar.gz"

echo "[2/6] Creating ${IMG_SIZE_MB} MiB GPT microSD image (ESP + ubuntu-tissot rootfs)..."
truncate -s "${IMG_SIZE_MB}M" "$OUT_IMG"
parted -s "$OUT_IMG" \
  mklabel gpt \
  mkpart ESP fat32 1MiB "${ESP_SIZE_MB}MiB" \
  set 1 esp on \
  mkpart ubuntu-tissot ext4 "${ESP_SIZE_MB}MiB" 100%

LOOP="$(sudo losetup --show -fP "$OUT_IMG")"
sudo mkfs.vfat -F 32 -n TISSOT-ESP "${LOOP}p1"
sudo mkfs.ext4 -F -L ubuntu-tissot "${LOOP}p2"

mkdir -p "$WORKDIR/mnt" "$WORKDIR/esp"
sudo mount "${LOOP}p2" "$WORKDIR/mnt"
sudo mkdir -p "$WORKDIR/mnt/boot/efi"
sudo mount "${LOOP}p1" "$WORKDIR/mnt/boot/efi"

echo "[3/6] Extracting Ubuntu 24.04 ARM64 rootfs + mainline MSM8953 kernel & firmware..."
sudo tar -xzf "$WORKDIR/ubuntu-base.tar.gz" -C "$WORKDIR/mnt"
sudo tar -xzf "$WORKDIR/$KERNEL_APK" -C "$WORKDIR/mnt" --exclude='.PKGINFO' --exclude='.SIGN*'
sudo tar -xzf "$WORKDIR/$FW_APK" -C "$WORKDIR/mnt" --exclude='.PKGINFO' --exclude='.SIGN*'

echo "[4/6] Writing GRUB config & configuring Ubuntu ARM64 packages, USB SSH & Mi A1 fstab..."
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
sudo mkdir -p "$WORKDIR/mnt/boot/efi/EFI/BOOT" "$WORKDIR/mnt/boot/efi/EFI/ubuntu" "$WORKDIR/mnt/boot/efi/boot"
sudo cp "$SCRIPT_DIR/grub.cfg" "$WORKDIR/mnt/boot/efi/boot/grub.cfg"
sudo cp "$SCRIPT_DIR/grub.cfg" "$WORKDIR/mnt/boot/efi/EFI/ubuntu/grub.cfg"
if [ -x /usr/bin/qemu-aarch64-static ]; then
  sudo cp /usr/bin/qemu-aarch64-static "$WORKDIR/mnt/usr/bin/"
fi
sudo cp /etc/resolv.conf "$WORKDIR/mnt/etc/resolv.conf"
sudo mount --bind /dev "$WORKDIR/mnt/dev"
sudo mount --bind /proc "$WORKDIR/mnt/proc"
sudo mount --bind /sys "$WORKDIR/mnt/sys"

sudo chroot "$WORKDIR/mnt" /bin/bash -eux <<'CHROOT_EOF'
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  systemd systemd-sysv initramfs-tools kmod \
  grub-efi-arm64-bin grub-common efibootmgr \
  network-manager openssh-server sudo locales ca-certificates \
  iproute2 iputils-ping nano htop fbset kbd \
  mesa-vulkan-drivers libgl1-mesa-dri

echo "tissot-ubuntu" > /etc/hostname
cat > /etc/hosts <<EOF
127.0.0.1 localhost
127.0.1.1 tissot-ubuntu
EOF

cat > /etc/fstab <<EOF
LABEL=ubuntu-tissot / ext4 defaults,noatime 0 1
LABEL=TISSOT-ESP /boot/efi vfat umask=0077 0 2
EOF

# Default user: ubuntu / ubuntu (sudo)
id -u ubuntu >/dev/null 2>&1 || useradd -m -G sudo,video,audio -s /bin/bash ubuntu
usermod -aG sudo,video,audio ubuntu || true
echo "ubuntu:ubuntu" | chpasswd
echo "root:tissot" | chpasswd

# Enable USB Gadget networking (RNDIS 172.16.42.1) for instant SSH over USB cable from PC
cat > /usr/local/sbin/tissot-usb-gadget.sh <<'GADGET_EOF'
#!/bin/sh
set -e
modprobe libcomposite 2>/dev/null || true
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config
G=/sys/kernel/config/usb_gadget/g1
[ -d "$G" ] && exit 0
mkdir -p "$G"
echo 0x1d6b > "$G/idVendor"
echo 0x0104 > "$G/idProduct"
mkdir -p "$G/strings/0x409"
echo "TISSOT-UBUNTU" > "$G/strings/0x409/serialnumber"
echo "Xiaomi" > "$G/strings/0x409/manufacturer"
echo "Mi A1 Ubuntu ARM64" > "$G/strings/0x409/product"
mkdir -p "$G/configs/c.1/strings/0x409"
echo "RNDIS" > "$G/configs/c.1/strings/0x409/configuration"
mkdir -p "$G/functions/rndis.usb0"
ln -s "$G/functions/rndis.usb0" "$G/configs/c.1/"
UDC="$(ls /sys/class/udc | head -n 1)"
[ -n "$UDC" ] && echo "$UDC" > "$G/UDC"
sleep 1
ip link set usb0 up 2>/dev/null || true
ip addr replace 172.16.42.1/24 dev usb0 2>/dev/null || true
GADGET_EOF
chmod +x /usr/local/sbin/tissot-usb-gadget.sh

cat > /etc/systemd/system/tissot-usb-gadget.service <<'SVC_EOF'
[Unit]
Description=Xiaomi Mi A1 USB RNDIS Gadget Networking (172.16.42.1)
After=local-fs.target

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/tissot-usb-gadget.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
SVC_EOF
systemctl enable tissot-usb-gadget.service ssh.service NetworkManager.service || true

# Include MSM8953 display/touch/USB modules in initramfs so screen lights up immediately
cat >> /etc/initramfs-tools/modules <<EOF
msm
drm_kms_helper
panel-xiaomi-tianma-nt35596
panel-xiaomi-ebbg-r63350
panel-xiaomi-otm1911
panel-mdss-ft8716-fhd
panel-mdss-ili7807-fhd
panel-mdss-nt35596-ebbg
panel-mdss-otm1911-fhd
panel-mdss-r63350
goodix_ts
edt-ft5x06
libcomposite
EOF

# Build initramfs with ext4 + mmc/sdhci + msm display modules
KVER="$(ls /lib/modules | head -n 1)"
depmod -a "$KVER" || true
update-initramfs -c -k "$KVER"
cp "/boot/initrd.img-$KVER" /boot/initrd.img

# Install standalone removable ARM64 GRUB EFI binary that keeps (memdisk) modules intact
# and automatically loads /boot/grub.cfg from TISSOT-ESP!
cat > /tmp/embed-grub.cfg <<'EMBED_EOF'
insmod part_gpt
insmod fat
insmod search
insmod search_label
insmod configfile
search --no-floppy --label --set=root TISSOT-ESP
configfile ($root)/boot/grub.cfg
EMBED_EOF

mkdir -p /boot/efi/EFI/BOOT /boot/efi/boot
grub-mkstandalone -O arm64-efi \
  -o /boot/efi/EFI/BOOT/BOOTAA64.EFI \
  "boot/grub/grub.cfg=/tmp/embed-grub.cfg" || \
  cp /usr/lib/grub/arm64-efi/monolithic/grubaa64.efi /boot/efi/EFI/BOOT/BOOTAA64.EFI
rm -f /tmp/embed-grub.cfg

cp /boot/vmlinuz /boot/efi/boot/vmlinuz
cp /boot/initrd.img /boot/efi/boot/initrd.img
cp /boot/dtbs/qcom/msm8953-xiaomi-tissot.dtb /boot/efi/boot/msm8953-xiaomi-tissot.dtb

apt-get clean
rm -rf /var/lib/apt/lists/*
CHROOT_EOF

echo "[5/6] Cleaning up chroot helpers..."
sudo rm -f "$WORKDIR/mnt/usr/bin/qemu-aarch64-static"

echo "[6/6] Syncing & unmounting cleanly..."
sync
sudo umount -R "$WORKDIR/mnt"
sudo losetup -d "$LOOP"
LOOP=""
echo "SUCCESS! Zero-brick Ubuntu 24.04 ARM64 microSD image ready: $OUT_IMG"

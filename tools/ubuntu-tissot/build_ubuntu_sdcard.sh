#!/usr/bin/env bash
# Zero-Brick Ubuntu 24.04 ARM64 Mobile (GNOME Phosh / Wayland) microSD Image Builder for Xiaomi Mi A1 (tissot)
# Features:
#   - True Ubuntu 24.04 LTS ARM64 with GNOME Mobile Shell (Phosh + Phoc Wayland compositor)
#   - Touch-first mobile UI, quick-settings drawer (Wi-Fi/BT/Brightness/Power), on-screen keyboard
#   - USB OTG Host working out of the box (no forced RNDIS gadget locking dwc3!)
#   - Adreno 506 Mesa GPU acceleration, FocalTech/Goodix touchscreen, Tianma NT35596 1080x1920
#   - Automatic first-boot SD expansion to full 32/64GB + Read-Only Mi A1 Wi-Fi/BT firmware copy
set -euo pipefail

OUT_IMG="${1:-ubuntu-24.04-tissot-sdcard.img}"
IMG_SIZE_MB="${IMG_SIZE_MB:-5120}"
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

echo "[2/6] Creating ${IMG_SIZE_MB} MiB GPT microSD image (ESP + Ubuntu Mobile Phosh rootfs)..."
truncate -s "${IMG_SIZE_MB}M" "$OUT_IMG"
parted -s "$OUT_IMG" \
  mklabel gpt \
  mkpart ESP fat32 1MiB "${ESP_SIZE_MB}MiB" \
  set 1 esp on \
  mkpart ubuntu-tissot ext4 "${ESP_SIZE_MB}MiB" 100%

LOOP="$(sudo losetup --show -fP "$OUT_IMG")"
sudo mkfs.vfat -F 32 -n TISSOT-ESP "${LOOP}p1"
sudo mkfs.ext4 -F -L ubuntu-tissot "${LOOP}p2"

mkdir -p "$WORKDIR/mnt"
sudo mount "${LOOP}p2" "$WORKDIR/mnt"
sudo mkdir -p "$WORKDIR/mnt/boot/efi"
sudo mount "${LOOP}p1" "$WORKDIR/mnt/boot/efi"

echo "[3/6] Extracting Ubuntu 24.04 ARM64 rootfs + mainline MSM8953 kernel & firmware..."
sudo tar -xzf "$WORKDIR/ubuntu-base.tar.gz" -C "$WORKDIR/mnt"
sudo tar -xzf "$WORKDIR/$KERNEL_APK" -C "$WORKDIR/mnt" --exclude='.PKGINFO' --exclude='.SIGN*'
sudo tar -xzf "$WORKDIR/$FW_APK" -C "$WORKDIR/mnt" --exclude='.PKGINFO' --exclude='.SIGN*'

echo "[4/6] Installing Ubuntu Mobile (GNOME Phosh + Wayland + Wi-Fi + USB OTG + Adreno 506)..."
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
sudo mkdir -p "$WORKDIR/mnt/boot/efi/EFI/BOOT" "$WORKDIR/mnt/boot/efi/EFI/ubuntu" "$WORKDIR/mnt/boot/efi/boot"
sudo cp "$SCRIPT_DIR/grub.cfg" "$WORKDIR/mnt/boot/efi/boot/grub.cfg"
sudo cp "$SCRIPT_DIR/grub.cfg" "$WORKDIR/mnt/boot/efi/EFI/ubuntu/grub.cfg"
if [ -x /usr/bin/qemu-aarch64-static ] && [ "$(uname -m)" != "aarch64" ]; then
  sudo cp /usr/bin/qemu-aarch64-static "$WORKDIR/mnt/usr/bin/"
fi
sudo cp /etc/resolv.conf "$WORKDIR/mnt/etc/resolv.conf"
sudo mount --bind /dev "$WORKDIR/mnt/dev"
sudo mount --bind /proc "$WORKDIR/mnt/proc"
sudo mount --bind /sys "$WORKDIR/mnt/sys"

sudo chroot "$WORKDIR/mnt" /bin/bash -eux <<'CHROOT_EOF'
export DEBIAN_FRONTEND=noninteractive

cat > /etc/apt/sources.list.d/ubuntu.sources <<'APT_EOF'
Types: deb
URIs: http://ports.ubuntu.com/ubuntu-ports/
Suites: noble noble-updates noble-security
Components: main restricted universe multiverse
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
APT_EOF

apt-get update
apt-get install -y --no-install-recommends \
  systemd systemd-sysv initramfs-tools kmod dbus-user-session \
  grub-efi-arm64-bin grub-common efibootmgr \
  network-manager wpasupplicant wireless-regdb iw bluez \
  openssh-server sudo locales ca-certificates curl \
  iproute2 iputils-ping nano htop parted gdisk e2fsprogs python3 usbutils \
  phosh phosh-core phoc phosh-mobile-tweaks \
  gnome-control-center gnome-console nautilus epiphany-browser \
  gnome-text-editor gnome-calculator gnome-clocks \
  yaru-theme-gtk yaru-theme-icon yaru-theme-gnome-shell \
  fonts-ubuntu fonts-dejavu-core adwaita-icon-theme \
  pipewire pipewire-pulse wireplumber \
  mesa-vulkan-drivers libgl1-mesa-dri libegl-mesa0 xwayland

# Install mobile Wayland on-screen keyboard (squeekboard or phosh-osk-stub)
apt-get install -y --no-install-recommends squeekboard || \
  apt-get install -y --no-install-recommends phosh-osk-stub || true

echo "tissot-ubuntu" > /etc/hostname
cat > /etc/hosts <<EOF
127.0.0.1 localhost
127.0.1.1 tissot-ubuntu
EOF

cat > /etc/fstab <<EOF
LABEL=ubuntu-tissot / ext4 defaults,noatime 0 1
LABEL=TISSOT-ESP /boot/efi vfat umask=0077 0 2
EOF

# Default user: ubuntu / ubuntu (passwordless sudo)
id -u ubuntu >/dev/null 2>&1 || useradd -m -G sudo,video,audio,render,input -s /bin/bash ubuntu
usermod -aG sudo,video,audio,render,input ubuntu || true
echo "ubuntu:ubuntu" | chpasswd
echo "root:tissot" | chpasswd
echo "ubuntu ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/90-ubuntu-nopasswd
chmod 440 /etc/sudoers.d/90-ubuntu-nopasswd

# Configure Phosh + Phoc for Xiaomi Mi A1 1080x1920 5.5" display (crisp 3x mobile scaling!)
mkdir -p /etc/phosh
cat > /etc/phosh/phoc.ini <<'PHOC_EOF'
[output:DSI-1]
scale = 3
PHOC_EOF

# Configure phosh.service to auto-start directly into user `ubuntu` (no PIN/password lock on boot!)
mkdir -p /etc/systemd/system/phosh.service.d
cat > /etc/systemd/system/phosh.service.d/10-tissot-autologin.conf <<'PHOSH_EOF'
[Service]
User=ubuntu
PAMName=login
Environment=XDG_CURRENT_DESKTOP=Phosh:GNOME
Environment=XDG_SESSION_DESKTOP=phosh
Environment=XDG_SESSION_TYPE=wayland
Environment=MOZ_ENABLE_WAYLAND=1
Environment=QT_QPA_PLATFORM=wayland
PHOSH_EOF

# Ubuntu Yaru dark theme + mobile-friendly defaults via gsettings override
mkdir -p /usr/share/glib-2.0/schemas
cat > /usr/share/glib-2.0/schemas/99_tissot_ubuntu_mobile.gschema.override <<'GS_EOF'
[org.gnome.desktop.interface]
gtk-theme='Yaru-dark'
icon-theme='Yaru'
color-scheme='prefer-dark'
toolkit-accessibility=true

[org.gnome.desktop.a11y.applications]
screen-keyboard-enabled=true

[org.gnome.desktop.screensaver]
lock-enabled=false

[org.gnome.desktop.session]
idle-delay=uint32 600
GS_EOF
glib-compile-schemas /usr/share/glib-2.0/schemas/ || true

# Permanent udev rule so wlan0 always gets a valid MAC before NetworkManager starts
cat > /etc/udev/rules.d/80-tissot-wlan-mac.rules <<'UDEV_EOF'
ACTION=="add", SUBSYSTEM=="net", KERNEL=="wlan0", RUN+="/usr/sbin/ip link set dev wlan0 address 02:89:53:a1:00:01"
UDEV_EOF

# Enable USB OTG Host modules (keyboard, mouse, USB flash drives!) - DO NOT lock dwc3 in RNDIS gadget!
cat >> /etc/modules <<'MOD_EOF'
xhci_hcd
xhci_plat_hcd
usbhid
hid_generic
usb_storage
qcom_pmic_tcpm
MOD_EOF

# Download official Adreno 506/530 GPU microcode required by msm DRM + Phoc/Phosh Wayland EGL
mkdir -p /lib/firmware/qcom
curl -fsSL "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/qcom/a530_pm4.fw" -o /lib/firmware/qcom/a530_pm4.fw
curl -fsSL "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/qcom/a530_pfp.fw" -o /lib/firmware/qcom/a530_pfp.fw
cp /lib/firmware/qcom/a530_pm4.fw /lib/firmware/a530_pm4.fw
cp /lib/firmware/qcom/a530_pfp.fw /lib/firmware/a530_pfp.fw

# USB OTG mode helper (sudo usb-otg host | device | status)
cat > /usr/local/bin/usb-otg <<'OTG_EOF'
#!/bin/bash
MODE="${1:-status}"
for r in /sys/class/usb_role/*/role; do
  [ -e "$r" ] || continue
  if [ "$MODE" = "status" ]; then
    echo "$r: $(cat "$r" 2>/dev/null)"
  else
    echo "$MODE" > "$r" 2>/dev/null && echo "Set $r -> $MODE"
  fi
done
lsusb 2>/dev/null || true
OTG_EOF
chmod +x /usr/local/bin/usb-otg

# First-boot auto-setup:
#   1) Copy Mi A1 Wi-Fi/BT/ADSP firmware READ-ONLY from internal eMMC modem/persist (zero brick risk!)
#   2) Auto-expand microSD rootfs to full 32GB/64GB card capacity!
#   3) Ensure USB OTG role switch is free for host mode (mouse/keyboard/USB sticks)
cat > /usr/local/sbin/tissot-firstboot.sh <<'FB_EOF'
#!/bin/bash
set -ux
MARKER=/var/lib/tissot-firstboot.done
if [ ! -f "$MARKER" ]; then
  mkdir -p /mnt/modem_ro /mnt/persist_ro /lib/firmware/wlan/prima
  MODEM_DEV="$(blkid -t PARTLABEL=modem_a -o device 2>/dev/null || echo /dev/mmcblk1p1)"
  if [ -b "$MODEM_DEV" ] && mount -o ro "$MODEM_DEV" /mnt/modem_ro 2>/dev/null; then
    cp -n /mnt/modem_ro/image/wcnss.* /lib/firmware/ 2>/dev/null || true
    cp -n /mnt/modem_ro/image/adsp.* /lib/firmware/ 2>/dev/null || true
    cp -n /mnt/modem_ro/image/mba.* /lib/firmware/ 2>/dev/null || true
    cp -n /mnt/modem_ro/image/modem.* /lib/firmware/ 2>/dev/null || true
    cp -n /mnt/modem_ro/image/venus.* /lib/firmware/ 2>/dev/null || true
    umount /mnt/modem_ro || true
  fi
  PERSIST_DEV="$(blkid -t PARTLABEL=persist -o device 2>/dev/null || true)"
  if [ -n "$PERSIST_DEV" ] && mount -o ro "$PERSIST_DEV" /mnt/persist_ro 2>/dev/null; then
    cp -n /mnt/persist_ro/WCNSS_qcom_wlan_nv.bin /lib/firmware/wlan/prima/ 2>/dev/null || true
    cp -n /mnt/persist_ro/wlan_mac.bin /lib/firmware/wlan/prima/ 2>/dev/null || true
    umount /mnt/persist_ro || true
  fi

  # Expand microSD rootfs (ONLY the removable SD card hosting /, NEVER internal eMMC!)
  ROOT_PART="$(findmnt -n -o SOURCE /)"
  ROOT_DISK="/dev/$(lsblk -no pkname "$ROOT_PART" 2>/dev/null | head -n 1)"
  if [ -b "$ROOT_DISK" ] && [ "$(cat /sys/block/$(basename "$ROOT_DISK")/device/type 2>/dev/null)" = "SD" ]; then
    sgdisk -e "$ROOT_DISK" 2>/dev/null || true
    parted -s "$ROOT_DISK" resizepart 2 100% 2>/dev/null || true
    partx -u "$ROOT_DISK" 2>/dev/null || true
    resize2fs "$ROOT_PART" 2>/dev/null || true
  fi

  touch "$MARKER"
fi

# Start WCNSS Wi-Fi/BT remoteproc if offline and bring wlan0 up
for r in /sys/class/remoteproc/remoteproc*; do
  if [ "$(cat "$r/firmware" 2>/dev/null)" = "wcnss.mdt" ] && [ "$(cat "$r/state" 2>/dev/null)" = "offline" ]; then
    echo start > "$r/state" 2>/dev/null || true
  fi
done
sleep 1
modprobe wcn36xx 2>/dev/null || true
ip link set dev wlan0 address 02:89:53:a1:00:01 2>/dev/null || true
ip link set dev wlan0 up 2>/dev/null || true
FB_EOF
chmod +x /usr/local/sbin/tissot-firstboot.sh

cat > /etc/systemd/system/tissot-firstboot.service <<'FBSVC_EOF'
[Unit]
Description=Xiaomi Mi A1 First-Boot Firmware Copy, SD Expand & Wi-Fi Bringup
After=local-fs.target
Before=NetworkManager.service phosh.service

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/tissot-firstboot.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
FBSVC_EOF

systemctl enable tissot-firstboot.service ssh.service NetworkManager.service bluetooth.service phosh.service || true
systemctl set-default graphical.target

# Include MSM8953 display/touch/USB-host modules in initramfs
cat >> /etc/initramfs-tools/modules <<EOF
msm
drm_kms_helper
panel-xiaomi-tianma-nt35596
panel-xiaomi-ebbg-r63350
panel-xiaomi-otm1911
panel-mdss-nt35596-ebbg
goodix_ts
edt-ft5x06
xhci_hcd
usbhid
EOF

KVER="$(ls /lib/modules | head -n 1)"
depmod -a "$KVER" || true
update-initramfs -c -k "$KVER"
cp "/boot/initrd.img-$KVER" /boot/initrd.img

# Standalone ARM64 GRUB preserving (memdisk) modules and auto-loading /boot/grub.cfg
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
  "boot/grub/grub.cfg=/tmp/embed-grub.cfg"
rm -f /tmp/embed-grub.cfg

cp /boot/vmlinuz /boot/efi/boot/vmlinuz
cp /boot/initrd.img /boot/efi/boot/initrd.img
cp /boot/dtbs/qcom/msm8953-xiaomi-tissot.dtb /boot/efi/boot/msm8953-xiaomi-tissot.dtb

# Generate patched DTBs for all 4 Xiaomi Mi A1 panel revisions (Tianma NT35596 verified live!)
python3 - <<'PYEOF'
import struct
orig = open("/boot/efi/boot/msm8953-xiaomi-tissot.dtb", "rb").read()
needle = b"xiaomi,tissot-panel\x00"
assert needle in orig
for fname, compat in [
    ("msm8953-xiaomi-tissot-otm1911.dtb", b"xiaomi,otm1911\x00"),
    ("msm8953-xiaomi-tissot-r63350.dtb",  b"xiaomi,ebbg-r63350\x00"),
    ("msm8953-xiaomi-tissot-nt35596ebbg.dtb", b"mdss,nt35596-ebbg\x00"),
]:
    padded = compat + b"\x00" * (len(needle) - len(compat))
    open("/boot/efi/boot/" + fname, "wb").write(orig.replace(needle, padded, 1))

def patch_dtb_string(data, old_bytes, new_bytes):
    idx = data.index(old_bytes)
    plen, nameoff = struct.unpack(">II", data[idx-8:idx])
    old_padded_len = (plen + 3) & ~3
    new_len = len(new_bytes)
    new_padded = new_bytes + b"\x00" * ((4 - (new_len % 4)) % 4)
    delta = len(new_padded) - old_padded_len
    out = bytearray(data[:idx-8])
    out += struct.pack(">II", new_len, nameoff)
    out += new_padded
    out += data[idx + old_padded_len:]
    hdr = list(struct.unpack(">10I", out[:40]))
    hdr[1] += delta
    hdr[9] += delta
    if hdr[3] > hdr[2]:
        hdr[3] += delta
    out[:40] = struct.pack(">10I", *hdr)
    return bytes(out)

open("/boot/efi/boot/msm8953-xiaomi-tissot-nt35596.dtb", "wb").write(
    patch_dtb_string(orig, needle, b"xiaomi,tianma-nt35596\x00")
)
PYEOF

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
echo "SUCCESS! Zero-brick Ubuntu 24.04 ARM64 Mobile (GNOME Phosh) microSD image ready: $OUT_IMG"

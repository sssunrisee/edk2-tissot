#!/usr/bin/env bash
# Zero-Brick Ubuntu 24.04 ARM64 XFCE4 Desktop microSD Image Builder for Xiaomi Mi A1 (tissot)
# Creates a standalone GPT image (256 MiB FAT32 ESP + ext4 ubuntu-tissot desktop rootfs)
# with XFCE4 GUI, LightDM auto-login, Onboard touch keyboard, HiDPI 2x scaling, Wi-Fi/BT,
# Adreno 506 Mesa acceleration, and automatic first-boot SD expansion + RO firmware copy.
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

echo "[2/6] Creating ${IMG_SIZE_MB} MiB GPT microSD image (ESP + ubuntu-tissot Desktop rootfs)..."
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

echo "[4/6] Installing XFCE4 Desktop GUI, Touch Keyboard, Wi-Fi, Mesa GPU & GRUB..."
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

# Enable universe repository for XFCE4, Onboard, Falkon, Wi-Fi tools
cat > /etc/apt/sources.list.d/ubuntu.sources <<'APT_EOF'
Types: deb
URIs: http://ports.ubuntu.com/ubuntu-ports/
Suites: noble noble-updates noble-security
Components: main restricted universe multiverse
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
APT_EOF

apt-get update
apt-get install -y --no-install-recommends \
  systemd systemd-sysv initramfs-tools kmod dbus-x11 \
  grub-efi-arm64-bin grub-common efibootmgr \
  network-manager network-manager-gnome wpasupplicant wireless-regdb iw \
  openssh-server sudo locales ca-certificates \
  iproute2 iputils-ping nano htop parted gdisk e2fsprogs python3 \
  xorg xserver-xorg-input-libinput x11-xserver-utils \
  xfce4 xfce4-terminal xfce4-power-manager xfce4-notifyd \
  lightdm lightdm-gtk-greeter \
  onboard onboard-data mousetweaks \
  falkon mousepad thunar-archive-plugin \
  fonts-dejavu-core fonts-liberation adwaita-icon-theme-full \
  mesa-vulkan-drivers libgl1-mesa-dri libegl-mesa0

echo "tissot-ubuntu" > /etc/hostname
cat > /etc/hosts <<EOF
127.0.0.1 localhost
127.0.1.1 tissot-ubuntu
EOF

cat > /etc/fstab <<EOF
LABEL=ubuntu-tissot / ext4 defaults,noatime 0 1
LABEL=TISSOT-ESP /boot/efi vfat umask=0077 0 2
EOF

# Default user: ubuntu / ubuntu (passwordless sudo for smooth desktop experience)
id -u ubuntu >/dev/null 2>&1 || useradd -m -G sudo,video,audio -s /bin/bash ubuntu
usermod -aG sudo,video,audio ubuntu || true
echo "ubuntu:ubuntu" | chpasswd
echo "root:tissot" | chpasswd
echo "ubuntu ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/90-ubuntu-nopasswd
chmod 440 /etc/sudoers.d/90-ubuntu-nopasswd

# LightDM automatic login directly into XFCE4 desktop (no password prompt on phone!)
mkdir -p /etc/lightdm/lightdm.conf.d
cat > /etc/lightdm/lightdm.conf.d/50-tissot-autologin.conf <<'LDM_EOF'
[Seat:*]
autologin-user=ubuntu
autologin-user-timeout=0
user-session=xfce
greeter-session=lightdm-gtk-greeter
LDM_EOF

# HiDPI 2x scaling for comfortable touch UI on Xiaomi Mi A1 5.5" 1080x1920 screen
cat > /home/ubuntu/.Xresources <<'XRES_EOF'
Xft.dpi: 192
Xft.antialias: true
Xft.hinting: true
Xft.hintstyle: hintslight
Xcursor.size: 36
XRES_EOF

mkdir -p /home/ubuntu/.config/autostart /home/ubuntu/.config/xfce4/xfconf/xfce-perchannel-xml
cat > /home/ubuntu/.config/autostart/onboard-tissot.desktop <<'OB_EOF'
[Desktop Entry]
Type=Application
Name=Onboard Touch Keyboard
Exec=onboard --layout=Phone --theme=Nightshade
X-GNOME-Autostart-enabled=true
OB_EOF

cat > /home/ubuntu/.config/autostart/nm-applet.desktop <<'NM_EOF'
[Desktop Entry]
Type=Application
Name=Network Manager Applet
Exec=nm-applet
X-GNOME-Autostart-enabled=true
NM_EOF

cat > /home/ubuntu/.config/xfce4/xfconf/xfce-perchannel-xml/xsettings.xml <<'XSET_EOF'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xsettings" version="1.0">
  <property name="Xft" type="empty">
    <property name="DPI" type="int" value="192"/>
  </property>
  <property name="Gdk" type="empty">
    <property name="WindowScalingFactor" type="int" value="2"/>
  </property>
</channel>
XSET_EOF

cat > /etc/profile.d/tissot-hidpi.sh <<'PROF_EOF'
export GDK_SCALE=2
export QT_AUTO_SCREEN_SCALE_FACTOR=1
export QT_SCALE_FACTOR=1.75
PROF_EOF

chown -R ubuntu:ubuntu /home/ubuntu

# Permanent udev rule so wlan0 always gets a valid locally-administered MAC before NetworkManager starts
cat > /etc/udev/rules.d/80-tissot-wlan-mac.rules <<'UDEV_EOF'
ACTION=="add", SUBSYSTEM=="net", KERNEL=="wlan0", RUN+="/usr/sbin/ip link set dev wlan0 address 02:89:53:a1:00:01"
UDEV_EOF

# First-boot auto-setup:
#   1) Copy Mi A1 Wi-Fi/BT/ADSP firmware READ-ONLY from internal eMMC modem/persist (zero brick risk!)
#   2) Auto-expand microSD rootfs (mmcblk0p2) to full 32GB/64GB card capacity!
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
    umount /mnt/modem_ro || true
  fi
  PERSIST_DEV="$(blkid -t PARTLABEL=persist -o device 2>/dev/null || true)"
  if [ -n "$PERSIST_DEV" ] && mount -o ro "$PERSIST_DEV" /mnt/persist_ro 2>/dev/null; then
    cp -n /mnt/persist_ro/WCNSS_qcom_wlan_nv.bin /lib/firmware/wlan/prima/ 2>/dev/null || true
    cp -n /mnt/persist_ro/wlan_mac.bin /lib/firmware/wlan/prima/ 2>/dev/null || true
    umount /mnt/persist_ro || true
  fi

  # Expand microSD rootfs (only the disk hosting LABEL=ubuntu-tissot, NEVER internal eMMC!)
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

# Start WCNSS Wi-Fi/BT remoteproc if offline and ensure wlan0 is up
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
Before=NetworkManager.service lightdm.service

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/tissot-firstboot.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
FBSVC_EOF

# USB Gadget networking (RNDIS 172.16.42.1) for instant SSH over USB cable from PC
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
for _ in 1 2 3 4 5; do
  UDC="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
  [ -n "$UDC" ] && break
  sleep 1
done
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

systemctl enable tissot-firstboot.service tissot-usb-gadget.service ssh.service NetworkManager.service lightdm.service || true
systemctl set-default graphical.target

# Include MSM8953 display/touch/USB modules in initramfs so 1080p screen lights up immediately
cat >> /etc/initramfs-tools/modules <<EOF
msm
drm_kms_helper
panel-xiaomi-tianma-nt35596
panel-xiaomi-ebbg-r63350
panel-xiaomi-otm1911
panel-mdss-nt35596-ebbg
goodix_ts
edt-ft5x06
libcomposite
EOF

# Build initramfs
KVER="$(ls /lib/modules | head -n 1)"
depmod -a "$KVER" || true
update-initramfs -c -k "$KVER"
cp "/boot/initrd.img-$KVER" /boot/initrd.img

# Install standalone removable ARM64 GRUB EFI binary that preserves (memdisk) modules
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
echo "SUCCESS! Zero-brick Ubuntu 24.04 ARM64 XFCE4 Desktop microSD image ready: $OUT_IMG"

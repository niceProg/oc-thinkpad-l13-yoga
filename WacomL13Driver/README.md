# WacomL13Driver (`056a:51f6`)

Driver userspace ringan (C + `IOHIDManager` + `CoreGraphics`) untuk digitizer **Wacom Pen and multitouch sensor** (`VID 0x056a`, `PID 0x51f6`) bawaan Lenovo ThinkPad L13 Yoga di macOS.

## Kenapa ini dibutuhkan?

Di macOS Sequoia (15.7.7), perangkat `056a:51f6` terdeteksi lewat USB dan hanya ditangani driver generik bawaan (`AppleUserUSBHostHIDDevice` → `AppleUserHIDEventDriver`). Akibatnya:

- **Touchscreen (jari)** tidak berfungsi karena laporan `TouchScreen` (`Report ID 0x0c`) diabaikan.
- **Pen stylus** hanya menggerakkan kursor dan tidak bisa klik/drag dengan normal.

## Fitur

- **Touchscreen (`Report ID 0x0c`)** — 1 jari: tap/klik, double-tap, dan drag; 2 jari: scroll vertikal & horizontal.
- **Pen Stylus (`Report ID 0x06`)** — hover, klik/drag, tekanan (`TipPressure` `0..4095`), *tilt* (`X/Y_Tilt`), dan tombol samping (`BarrelSwitch`) untuk klik kanan.
- **Palm rejection** — otomatis mengabaikan sentuhan jari saat stylus dekat layar (+ jeda 250 ms).
- **Mode `seize`** — mengambil alih perangkat dari driver generik agar tidak bentrok; dilepas bersih saat dihentikan.

## Build & uji coba

Butuh Xcode Command Line Tools (`clang`):

```bash
cd WacomL13Driver
clang -O2 -Wall -Wextra wacom_l13_driver.c -o wacom_l13_driver \
  -framework IOKit -framework CoreFoundation -framework CoreGraphics

clang -O2 -Wall -Wextra wacom_probe.c -o wacom_probe \
  -framework IOKit -framework CoreFoundation -framework CoreGraphics
```

Jalankan dengan log debug untuk uji coba:

```bash
./wacom_l13_driver --debug
```

Opsi tambahan:
- `--no-seize` — membaca laporan tanpa mengambil alih perangkat dari macOS.
- `./wacom_probe 15` — merekam raw HID report selama 15 detik untuk diagnosa.

## Auto-start saat login (LaunchAgent)

Salin binary ke `~/WacomL13Driver`, lalu buat dan load LaunchAgent:

```bash
INSTALL_DIR="$HOME/WacomL13Driver"
mkdir -p "$INSTALL_DIR" "$HOME/Library/LaunchAgents"
cp wacom_l13_driver "$INSTALL_DIR/"
sed "s|__INSTALL_DIR__|$INSTALL_DIR|g" com.wacom.l13-driver.plist.template \
  > "$HOME/Library/LaunchAgents/com.wacom.l13-driver.plist"
launchctl bootstrap "gui/$(id -u)" "$HOME/Library/LaunchAgents/com.wacom.l13-driver.plist"
```

### Izin macOS (wajib sekali saja)

Tambahkan `$HOME/WacomL13Driver/wacom_l13_driver` ke kedua menu ini dan aktifkan toggle **ON**:

1. **System Settings → Privacy & Security → Input Monitoring**
2. **System Settings → Privacy & Security → Accessibility**

Cek status lewat log:

```bash
tail -n 20 ~/WacomL13Driver/driver.log
```

Berhasil jika muncul:

```text
Connected: Pen and multitouch sensor (0x056a:0x51f6), display=1920x1080, seize=1
```

## Uninstall

```bash
launchctl bootout "gui/$(id -u)/com.wacom.l13-driver"
rm -f "$HOME/Library/LaunchAgents/com.wacom.l13-driver.plist"
rm -rf "$HOME/WacomL13Driver"
```

## Catatan

Driver ini dibuat untuk `056a:51f6` (resolusi touch `11752 × 6608`, pen `29376 × 16524`, macOS 15.7.7). Untuk sensor lipat / hotkey khusus ThinkPad Yoga (mis. mematikan keyboard otomatis di mode tablet), tetap diperlukan konfigurasi `YogaSMC.kext` di EFI OpenCore secara terpisah.

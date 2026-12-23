# OpenCore EFI — ThinkPad L13 Yoga (i5-10310U / UHD 620)

OpenCore EFI untuk Lenovo ThinkPad L13 Yoga (Comet Lake-U), berjalan stabil di
**macOS 15.7.7 Sequoia** (build 24G720).

> ⚠️ **Identitas SMBIOS sudah disanitasi.** `SystemSerialNumber`, `MLB`, `SystemUUID`, dan `ROM` di
> `EFI/OC/config.plist` diisi placeholder. **Kamu wajib membuat sendiri** sebelum dipakai — lihat
> [Sebelum dipakai](#sebelum-dipakai) di bawah. EFI ini tidak akan bisa memakai iMessage/FaceTime
> dan bisa gagal boot bersih kalau placeholder dibiarkan.

## Spesifikasi mesin

| | |
|---|---|
| Laptop | Lenovo ThinkPad L13 Yoga |
| CPU | Intel Core i5-10310U (Comet Lake-U) |
| iGPU | Intel UHD Graphics 620 |
| SMBIOS | `MacBookPro16,3` |
| OpenCore | 1.0.7 (REL-107) |
| macOS | 15.7.7 (24G720) |
| SecureBootModel | `Disabled` |
| boot-args | `-v igfxonln=1 keepsyms=1 debug=0x100` |

## Status fungsi

| Fungsi | Status |
|---|---|
| Audio (AppleALC, `layout-id` 15) | ✅ |
| Wi-Fi (AirportItlwm + IO80211FamilyLegacy) | ✅ |
| Bluetooth (IntelBluetoothFirmware + BlueToolFixup) | ✅ |
| Ethernet (IntelMausi) | ✅ |
| Trackpad / keyboard (VoodooPS2 + VoodooSMBus) | ✅ |
| Baterai & sensor SMC (VirtualSMC) | ✅ |
| Sleep / wake S3 | ✅ diuji |
| USB mapping (USBToolBox + UTBMap) | ✅ |
| Webcam | ✅ (kernel panic sudah diperbaiki) |
| Touchscreen & Pen Stylus Wacom (`056a:51f6`) | ✅ via [WacomL13Driver](WacomL13Driver/) |

## Isi

### ACPI (7 SSDT)

`SSDT-AWAC` · `SSDT-EC` · `SSDT-GPRW` · `SSDT-PLUG` · `SSDT-PNLF` · `SSDT-USBX` · `SSDT-XOSI`

### Kext (25)

**Inti** — Lilu, VirtualSMC, WhateverGreen, AppleALC, RestrictEvents, AMFIPass, NVMeFix

**SMC** — SMCBatteryManager, SMCProcessor, SMCSuperIO

**Jaringan** — IntelMausi, AirportItlwm, itlwm, IO80211FamilyLegacy, IOSkywalkFamily, HoRNDIS

**Bluetooth** — IntelBluetoothFirmware, IntelBTPatcher, BlueToolFixup

**Input** — VoodooPS2Controller, VoodooSMBus, BrightnessKeys, ECEnabler

**USB** — USBToolBox, UTBMap

> `UTBMap.kext` berisi peta port USB **khusus mesin ini**. Di laptop lain kamu harus membuat ulang
> dengan [USBToolBox](https://github.com/USBToolBox/tool).

### Driver UEFI

`OpenRuntime.efi` · `HfsPlus.efi` · `ResetNvramEntry.efi`

### Tools

`OpenShell.efi` (Auxiliary — tekan **Spasi** di picker OpenCore untuk memunculkannya)

## Setup

### 1. Siapkan BIOS

Masuk BIOS (F1 saat boot), lalu atur:

| Opsi | Nilai |
|---|---|
| Secure Boot | **Disabled** |
| Intel VT-d | Disabled (atau biarkan aktif, `DisableIoMapper` sudah ON) |
| CFG Lock | Disabled — kalau tidak ada opsinya, biarkan (`AppleCpuPmCfgLock` sudah ON) |
| Thunderbolt Security | No Security |
| Sleep State | **Linux / S3** |
| Fn Ctrl Key Swap | sesuai selera |

### 2. Ambil EFI ini

```bash
git clone https://github.com/niceProg/oc-thinkpad-l13-yoga.git
cd oc-thinkpad-l13-yoga
```

### 3. Buat identitas SMBIOS sendiri (WAJIB)

Placeholder di repo ini **tidak akan berfungsi**. Buat yang unik dengan
[GenSMBIOS](https://github.com/corpnewt/GenSMBIOS):

```bash
git clone https://github.com/corpnewt/GenSMBIOS.git
cd GenSMBIOS && ./GenSMBIOS.command
```

Pilih menu `3` → ketik `MacBookPro16,3` → salin hasilnya ke
`EFI/OC/config.plist` bagian `PlatformInfo → Generic`:

| Field | Isi dengan |
|---|---|
| `SystemSerialNumber` | Serial dari GenSMBIOS |
| `MLB` | Board Serial dari GenSMBIOS |
| `SystemUUID` | SmUUID dari GenSMBIOS |
| `ROM` | MAC address Ethernet-mu, format `<data>` (6 byte) |

Edit pakai [ProperTree](https://github.com/corpnewt/ProperTree) atau OCAuxiliaryTools —
**jangan** pakai editor teks biasa.

### 4. Buat ulang peta USB

`UTBMap.kext` di repo ini adalah peta port milik mesin asal. Kalau port USB-mu berbeda
(varian L13 Yoga Gen 1 vs Gen 2, atau laptop lain), buat ulang dengan
[USBToolBox](https://github.com/USBToolBox/tool), lalu ganti `EFI/OC/Kexts/UTBMap.kext`.

### 5. Pasang ke partisi EFI

Mount partisi EFI (butuh sudo):

```bash
diskutil list                        # cari partisi bertipe EFI, mis. disk0s1
sudo diskutil mount disk0s1
```

Backup EFI lama dulu, baru salin yang baru:

```bash
cp -R /Volumes/EFI/EFI ~/Desktop/EFI-BACKUP-$(date +%Y%m%d-%H%M%S)
rm -rf /Volumes/EFI/EFI
cp -R ./EFI /Volumes/EFI/
```

Simpan config yang terbukti boot sebagai jaring pengaman, lalu lepas mount:

```bash
cp /Volumes/EFI/EFI/OC/config.plist /Volumes/EFI/RESCUE.plist
sync
diskutil unmount disk0s1
```

Reboot. Kalau memasang dari USB installer, langkahnya sama — mount EFI di flashdisk-nya.

### 6. Setelah stabil

Buang flag debug dari `NVRAM → 7C436110-... → boot-args`:

```
-v igfxonln=1 keepsyms=1 debug=0x100     →     igfxonln=1
```

Lalu reset NVRAM sekali lewat entri **Reset NVRAM** di picker OpenCore.

## Pemulihan kalau gagal boot

`OpenShell.efi` tersedia di picker (tekan Spasi karena `HideAuxiliary=True`). Simpan salinan config
yang terbukti boot sebagai `RESCUE.plist` di root partisi EFI, lalu dari UEFI Shell:

```
map -r
fs0:
cp fs0:\RESCUE.plist fs0:\EFI\OC\config.plist
reset
```

Sesuaikan `fs0:` dengan hasil `map -r` kalau partisi EFI-mu bukan `fs0`.

## Lisensi

Konfigurasi ini dibagikan apa adanya. Kext, driver, dan OpenCore tunduk pada lisensi masing-masing
pemiliknya. Pakai dengan risiko sendiri.

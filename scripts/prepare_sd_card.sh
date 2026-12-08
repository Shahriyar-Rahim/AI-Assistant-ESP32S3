#!/usr/bin/env bash
set -euo pipefail

if [[ $# -eq 2 && "$1" == "--serial" ]]; then
    transfer_mode="serial"
    serial_port="$2"
    if [[ -z "$serial_port" ]]; then
        printf 'A serial port is required after --serial.\n' >&2
        exit 2
    fi
elif [[ $# -eq 1 && -d "$1" ]]; then
    transfer_mode="mounted-card"
    card_root="$1"
else
    printf 'Usage: %s <mounted-FAT32-card> | --serial <port>\n' "$0" >&2
    exit 2
fi

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
model_root="$repo_root/firmware/managed_components/espressif__esp-sr/model"
wake_source="$model_root/wakenet_model/wn10_en_heybuddy"
multinet_source="$model_root/multinet_model/mn7_en"
fst_source="$model_root/multinet_model/fst"

for required in \
    "$wake_source/wn10_data_p1" \
    "$wake_source/_MODEL_INFO_p1" \
    "$multinet_source/_MODEL_INFO_" \
    "$multinet_source/mn7_data" \
    "$fst_source"; do
    if [[ ! -e "$required" ]]; then
        printf 'Required ESP-SR model asset is missing: %s\n' "$required" >&2
        printf 'Build the firmware once so PlatformIO downloads the ESP-SR component.\n' >&2
        exit 1
    fi
done

if [[ "$transfer_mode" == "serial" ]]; then
    stage_root="$(mktemp -d "${TMPDIR:-/tmp}/buddy-sd-upload.XXXXXX")"
    trap 'rm -rf -- "$stage_root"' EXIT
    card_root="$stage_root"
fi

mkdir -p "$card_root/models/wn10_en_heybuddy" "$card_root/models/fst"
cp "$wake_source/wn10_data_p1" "$card_root/models/wn10_en_heybuddy/wn10_data"
cp "$wake_source/_MODEL_INFO_p1" "$card_root/models/wn10_en_heybuddy/_MODEL_INFO_"
cp -R "$multinet_source" "$card_root/models/"
cp -R "$fst_source/." "$card_root/models/fst/"
cp "$multinet_source/_MODEL_INFO_" "$card_root/models/fst/_MODEL_INFO_"

if [[ "$transfer_mode" == "serial" ]]; then
    python3 "$repo_root/scripts/upload_sd_card.py" --port "$serial_port" --source "$card_root"
else
    printf 'Copied offline English speech models to %s/models\n' "$card_root"
fi

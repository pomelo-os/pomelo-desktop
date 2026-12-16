#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生假的 sysfs 與 /proc 樹（測試用）。用法：make-fake.sh 目標資料夾 情境...
#   情境：amd intel vm nvidia-nodrv nouveau other   （可以放好幾個）；一律產生 proc（容器、服務、敏感參數）與 models
D=$1; shift
rm -rf "$D"; mkdir -p "$D/sys/bus/pci/devices" "$D/sys/bus/pci/drivers" "$D/sys/class/drm" "$D/proc" "$D/home/.local/share/pomelo/assistant/models"
UID_=$(id -u)
n=0
mkpci() { # 位址 vendor device 驅動 卡名 [class]
	d="$D/sys/bus/pci/devices/$1"; mkdir -p "$d"
	echo "${6:-0x030000}" > "$d/class"; echo "$2" > "$d/vendor"; echo "$3" > "$d/device"
	if [ -n "$4" ]; then mkdir -p "$D/sys/bus/pci/drivers/$4"; ln -s "../../../bus/pci/drivers/$4" "$d/driver"; fi
	mkdir -p "$D/sys/class/drm/$5"; ln -s "../../../bus/pci/devices/$1" "$D/sys/class/drm/$5/device"
}
for sc in "$@"; do
	case $sc in
	amd)
		mkpci 0000:0a:00.0 0x1002 0x744c amdgpu card$n; d="$D/sys/bus/pci/devices/0000:0a:00.0"
		echo 37 > $d/gpu_busy_percent; echo 25753026560 > $d/mem_info_vram_total; echo 9663676416 > $d/mem_info_vram_used
		echo 33554432000 > $d/mem_info_gtt_total; echo 1073741824 > $d/mem_info_gtt_used; echo "AMD Radeon RX 7900 XTX" > $d/product_name
		printf '0: 500Mhz\n1: 1500Mhz *\n2: 2500Mhz\n' > $d/pp_dpm_sclk; printf '0: 96Mhz\n1: 1249Mhz *\n' > $d/pp_dpm_mclk
		echo "16.0 GT/s PCIe" > $d/current_link_speed; echo 16 > $d/current_link_width; echo "16.0 GT/s PCIe" > $d/max_link_speed; echo 16 > $d/max_link_width
		mkdir -p $d/hwmon/hwmon3; h=$d/hwmon/hwmon3; echo 67000 > $h/temp1_input; echo 1320 > $h/fan1_input; echo 120 > $h/pwm1; echo 255 > $h/pwm1_max
		echo 212000000 > $h/power1_average; echo 355000000 > $h/power1_cap
		mkdir -p "$D/sys/class/drm/card$n-DP-1"; echo connected > "$D/sys/class/drm/card$n-DP-1/status"
		n=$((n+1));;
	intel)
		mkpci 0000:00:02.0 0x8086 0x4c8b i915 card$n; c="$D/sys/class/drm/card$n"
		echo 350 > $c/gt_cur_freq_mhz; echo 1300 > $c/gt_max_freq_mhz
		mkdir -p "$c-HDMI-A-1"; echo connected > "$c-HDMI-A-1/status"
		n=$((n+1));;
	vm) mkpci 0000:00:01.0 0x1af4 0x1050 virtio-pci card$n; n=$((n+1));;
	nvidia-nodrv) mkpci 0000:02:00.0 0x10de 0x2684 "" card$n; n=$((n+1));;
	nouveau) mkpci 0000:02:00.0 0x10de 0x2684 nouveau card$n; n=$((n+1));;
	other) mkpci 0000:05:00.0 0x1a03 0x2000 ast card$n; n=$((n+1));;
	esac
done
# --- proc
HEX1=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
HEX2=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
HEX3=cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc
mkproc() { # pid uid comm cgroup cmdline(以 | 分隔)
	p="$D/proc/$1"; mkdir -p "$p/fd"; echo "$3" > "$p/comm"; printf 'Name:\t%s\nUid:\t%s\t%s\t%s\t%s\n' "$3" "$2" "$2" "$2" "$2" > "$p/status"
	printf '%s\n' "$4" > "$p/cgroup"; printf '%s' "$5" | tr '|' '\0' > "$p/cmdline"; printf '\0' >> "$p/cmdline"
}
mkproc 1201 $UID_ python "0::/system.slice/docker-$HEX1.scope" "python|train.py|--token=hf_abcdefABCDEF123456|--epochs|3|--api-key|sk-live-123456789|--url|http://bob:pw123@example.com/x"
mkproc 1202 $UID_ ollama "0::/system.slice/ollama.service" "/usr/local/bin/ollama|runner|--model|/home/x/.ollama/models/blobs/sha256-aaa|--port|40001"
mkproc 1203 $UID_ llama-server "12:cpu:/machine.slice/libpod-$HEX2.scope
0::/machine.slice/libpod-$HEX2.scope" "/usr/local/bin/llama-server|-m|$D/home/models/qwen2.5-7b-instruct-q4_k_m.gguf|--port|${FAKE_LLAMA_PORT:-18080}|-ngl|99|-c|8192"
mkproc 1204 0 Xorg "0::/system.slice/gdm.service" "/usr/lib/xorg/Xorg|:0"
mkproc 4242 0 python3 "0::/kubepods.slice/kubepods-burstable.slice/kubepods-burstable-pod123.slice/cri-containerd-$HEX3.scope" "python3|app.py|--password|hunter2"
for i in 1 2 3 4 5 6 7; do mkproc $((1300+i)) $UID_ python "0::/user.slice/user-1000.slice/session-3.scope" "python|job$i.py"; done
mkproc 1205 $UID_ blender "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-blender.scope" "blender"
mkdir -p "$D/home/models"
truncate -s 4683000000 "$D/home/models/qwen2.5-7b-instruct-q4_k_m.gguf"
truncate -s 21000000000 "$D/home/models/Llama-3.3-70B-Instruct-Q2_K.gguf"
truncate -s 1900000000 "$D/home/.local/share/pomelo/assistant/models/Qwen3-VL-2B-Instruct-IQ4_XS.gguf"
printf '7f00-7f01 r--p 00000000 08:01 1 %s/home/models/qwen2.5-7b-instruct-q4_k_m.gguf\n' "$D" > "$D/proc/1203/maps"
# Ollama 已安裝模型（manifests＋設定 blob）
O="$D/home/.ollama/models"; mkdir -p "$O/manifests/registry.ollama.ai/library/llama3.2" "$O/manifests/registry.ollama.ai/library/qwen2.5" "$O/manifests/registry.ollama.ai/someone/coder" "$O/blobs"
echo '{"model_format":"gguf","model_family":"llama","model_type":"3.2B","file_type":"Q4_K_M"}' > "$O/blobs/sha256-cfg1"
echo '{"model_format":"gguf","model_family":"qwen2","model_type":"7.6B","file_type":"Q4_K_M"}' > "$O/blobs/sha256-cfg2"
echo '{"schemaVersion":2,"config":{"digest":"sha256:cfg1","size":80},"layers":[{"size":2019377376},{"size":1429}]}' > "$O/manifests/registry.ollama.ai/library/llama3.2/latest"
echo '{"schemaVersion":2,"config":{"digest":"sha256:cfg2","size":80},"layers":[{"size":4683073184},{"size":1500}]}' > "$O/manifests/registry.ollama.ai/library/qwen2.5/7b"
echo '{"schemaVersion":2,"config":{"digest":"sha256:cfg2","size":80},"layers":[{"size":9000000000}]}' > "$O/manifests/registry.ollama.ai/someone/coder/14b"
# Hugging Face 快取
H="$D/home/.cache/huggingface/hub/models--mistralai--Mistral-7B-Instruct-v0.3"; mkdir -p "$H/blobs" "$H/snapshots/abc"
truncate -s 14500000000 "$H/blobs/b1"; ln -s ../../blobs/b1 "$H/snapshots/abc/model-00001-of-00002.safetensors"
echo "fake tree in $D"

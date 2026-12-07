# PascalGPU-macOS

**macOS 上的 NVIDIA GTX 1050（Pascal GP107）Vulkan 驅動。** 讓原本在 macOS 完全不能用的 GTX 1050 Mobile，透過 Vulkan 執行計算與離屏繪圖：

- kernel 驅動（kext）
- Mesa NVK 的 macOS 後端
- 開機自動初始化

| | |
|---|---|
| 測試機 | Lenovo IdeaPad 330-17ICH（i7-8750H、Intel UHD 630 負責顯示、GTX 1050 Mobile 4 GB `10de:1c8d`） |
| 系統 | macOS Tahoe 26.7.3（x86_64 Hackintosh，OpenCore） |
| 目前版本 | kext 0.43（多程式共用）＋ Mesa 25.2.8 NVK |

> ⚠️ **這不是 Metal 驅動。** GTX 1050 不會出現在 `MTLCopyAllDevices()`，macOS 桌面、Safari、一般 App 與遊戲都不會用到它。只有使用 Vulkan 的程式（或透過 MoltenVK 以外的 Vulkan 路徑）能用它。
>
> 這是實驗性質的個人專案。kernel 驅動出錯可能造成 kernel panic，請先準備好不注入 kext 的 OpenCore 開機項目。

---

## 目錄

- [可用程度](#可用程度)
- [架構](#架構)
- [實現原理](#實現原理)
- [安裝與使用](#安裝與使用)
- [儲存庫結構](#儲存庫結構)
- [未來開發](#未來開發)
- [致謝](#致謝)
- [授權](#授權)

---

## 可用程度

| 功能 | 狀態 | 說明 |
|---|---|---|
| GPU POST、VRAM、PCIe | ✅ | 開機約 33 ms 完成 devinit，VRAM 4096 MB |
| 韌體鏈：VPR scrub、ACR、SEC2、FECS/GPCCS | ✅ | 使用 linux-firmware 中 NVIDIA 簽章的韌體 |
| GR（3D/compute）引擎、golden context | ✅ | |
| 原生 GPU 虛擬記憶體與 pushbuffer 提交 | ✅ | 每個程式有獨立的 GPU 位址空間，最多同時 8 個 |
| Vulkan 1.3（NVK） | ✅ | `vulkaninfo`、compute shader、離屏繪圖 |
| 視窗輸出 | ✅ | `VK_EXT_metal_surface`：GTX 繪圖，畫面複製到 Intel GPU 的 `CAMetalLayer` 顯示（vkcube 可正常轉動） |
| 多程式同時使用 | ✅ | 兩個 vkcube 同時執行；提交 round trip 約 30 µs（單程式）、約 160 µs（多程式並行） |
| 開機自動初始化 | ✅ | LaunchDaemon 在開機時執行 `kextdev ready`，並有 panic 防護 |
| llama.cpp（Vulkan 後端） | ✅ | 推論結果與 CPU 逐字相同；但速度比 CPU 慢（見下方實測），context 需 ≤ 約 2048 |
| 單次配置超過 256 MiB、每程式超過 1 GiB | ❌ | kext 的限制 |
| 調頻（核心時脈高於開機的 607 MHz） | ❌ | 需要 NVIDIA 簽章的 PMU 韌體，目前無解 |
| Metal / OpenGL / OpenCL / 桌面加速 | ❌ | 見[未來開發](#未來開發) |
| 程式之間的安全隔離 | ⚠️ | 位址空間互相隔離，但 fence 放在共用 channel 的 VM 裡；能防意外，不能防惡意 GPU 程式 |

### 實測：llama.cpp

模型：Qwen2.5-0.5B-Instruct Q4_K_M，greedy 解碼下 GPU 與 CPU 輸出逐字相同。

| 後端 | pp128（tokens/s） | tg32（tokens/s） |
|---|---|---|
| GTX 1050（Vulkan，全部 offload） | 16.5 | 4.1 |
| i7-8750H CPU | 16.0 | 約 40 |

**結論：目前跑 LLM 比 CPU 慢很多。** 主要原因有兩個：
- GPU 鎖在 607 MHz，大約是正常時脈的三分之一；
- 所有 buffer 都放在固定住的系統記憶體，GPU 每次讀取都要走 PCIe，沒有用到 VRAM 的頻寬。

這兩點都列在未來開發中。

---

## 架構

```mermaid
flowchart TD
  subgraph USER["User space"]
    APP["Vulkan 程式<br/>vkcube · llama.cpp · vulkaninfo"]
    LDR["Khronos Vulkan loader<br/>/usr/local/lib/libvulkan.dylib"]
    NVK["Mesa NVK + NAK shader compiler<br/>libvulkan_nouveau.dylib"]
    KMD["nvkmd/xnu 後端（mesa/patches）<br/>BO · VM bind · push 提交 · fence 等待"]
    WSI["WSI: VK_EXT_metal_surface"]
    CTL["pascalgpuctl · kextdev<br/>開機: gpu-autoinit (LaunchDaemon)"]
    FW["linux-firmware（使用者自備）<br/>/usr/local/share/pascalgpu/firmware"]
  end
  subgraph KERNEL["Kernel"]
    UC["PascalGPUUserClient<br/>IOKit selectors 0–16"]
    PP["PascalGPU.kext<br/>每個 client 獨立 page table · 共用 GR channel<br/>hold / continuation 排程 · state restore"]
  end
  GPU["GTX 1050 (GP107)<br/>FECS · GPCCS · SEC2 · GR"]
  IGPU["Intel UHD 630<br/>（負責顯示）"]

  APP --> LDR --> NVK --> KMD
  KMD -- "IOConnectCallMethod / IOConnectMapMemory" --> UC
  CTL -- "韌體上傳 · WPR · ACR 啟動" --> UC
  FW --> CTL
  UC --> PP
  PP -- "MMIO · pushbuffer · page table" --> GPU
  NVK --> WSI -. "每格畫面複製到 CAMetalLayer" .-> IGPU
```

---

## 實現原理

### 1. 開機與韌體鏈

1. OpenCore 注入 `PascalGPU.kext`（需要 boot-arg `-ppost`）。kext 匹配到 GTX 1050 之後，自己執行 VBIOS devinit，把 GPU 從冷開機狀態帶起來（POST）。
2. LaunchDaemon `gpu-autoinit` 等 kext 出現後，執行 `kextdev ready`，由 `pascalgpuctl` 依序完成：
   - **reset** GPU；
   - 上傳 linux-firmware 的 GP10x 韌體，kext 會逐一核對 SHA-256 白名單；
   - 執行 **VPR scrubber**（NVDEC）；
   - 載入 **WPR** 映像，其中包含 FECS、GPCCS、SEC2 的 LS images，由 `firmware/build_wpr.py` 依 Nouveau 的格式產生；
   - 由 **ACR**（在 SEC2 上執行）驗證簽章並啟動 FECS/GPCCS，建立 GR 的 golden context。
3. 如果上一次初始化沒有跑完（例如 panic），下次開機會跳過自動初始化，避免重開機後又陷入 panic 迴圈。

### 2. 記憶體與位址空間

- **BO（buffer object）**：每個 Vulkan 配置都是一個 kernel BO，也就是固定住、清零的系統記憶體。CPU 用 `IOConnectMapMemory` 對應，GPU 透過頁表存取，兩邊看到的是同一批 page，不需要複製。
- **每個程式獨立的 GPU VA**：kext 替每個 client 維護一份 shadow PD1（entry 8–127），PD0/PT 頁表從 VRAM pool 配置。切換 client 時，改寫 live PD1 並 flush TLB。

### 3. 提交與排程

- NVK 照常產生 NVIDIA pushbuffer（與 Linux 上相同的 class/method）。`nvkmd/xnu` 透過 selector 把 push 位址交給 kext，kext 把它放進共用的 GR channel，再等待 fence。
- **state restore**：不同程式交替使用 GR 時，Mesa 會準備一段 preamble，kext 在必要時先插入它。preamble 包含 init push、完整的 queue state 和各種 cache invalidate。
- **hold / continuation**：一個程式的工作被切成多段時，會用 hold 旗標鎖住 GPU，後續段落帶 continuation 旗標。工作完成並閒置 2 秒，或總計超過 10 秒時，hold 自動失效。這樣分段的工作不會被其他程式插進來。

### 4. 顯示

GTX 1050 在這台機器上沒有接任何顯示輸出。Vulkan swapchain 的影像由 GTX 畫好後，複製到 Intel GPU 的 `CAMetalLayer`，由 macOS 正常合成到螢幕。

---

## 安裝與使用

### 需求

- macOS x86_64 + OpenCore，GTX 1050 Mobile（GP107）。其他 Pascal 晶片沒有測試過。
- Command Line Tools（提供 kernel headers）、Python 3、cmake、meson、ninja、Rust。
- 一份 [linux-firmware](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git)（以下用 `~/src/linux-firmware` 表示）。
- 建置 Mesa 需要：LLVM 19 + clang + SPIRV-LLVM-Translator + libclc 19，以及 libdrm 2.4.123 的標頭。

### 步驟

**1. 編譯 kext**
```bash
kext/PascalGPU/build.sh ~/src/linux-firmware
```
輸出的 sha256 應該是 `74aae9682e7bca0a3d681f02446085e92cf2aba93cb53126fb660147d98aa92d`。這是可重現建置，與作者實際部署的 0.43 位元組完全相同。

**2. 安裝韌體**（逐一驗證 SHA-256，並產生 WPR）
```bash
sudo firmware/install-firmware.sh ~/src/linux-firmware
```

**3. 安裝工具、kext 與開機初始化**
```bash
sudo tools/install-tools.sh
```

**4. 部署到 OpenCore EFI**：先在 `config.plist` 的 boot-args 加入 `-ppost`，再執行：
```bash
sudo kextdev install
```
這一步會備份原本的 config.plist，然後重開機。

**5. 建置並安裝 Vulkan 堆疊**
```bash
LIBDRM_INC=~/src/libdrm-2.4.123 mesa/build-mesa.sh ~/src/mesa-25.2.8 ~/build/mesa-nvk
```
```bash
sudo tools/install-vulkan.sh ~/build/mesa-nvk/src/nouveau/vulkan/libvulkan_nouveau.dylib ~/build/vulkan-loader/loader/libvulkan.1.4.370.dylib
```
Vulkan-Loader 請另外從 KhronosGroup 建置。

**6. 驗證**
```bash
vulkaninfo --summary
```
應該看到 `NVIDIA GeForce GTX 1050 (PascalGPU)`。也可以跑測試：
```bash
tests/build.sh && tests/nvpush_test && tests/nvmulti_test
```

### 常用指令

| 指令 | 用途 |
|---|---|
| `sudo kextdev status` | kext 與 GPU 狀態 |
| `sudo kextdev ready` | 手動初始化 GPU（開機時會自動執行） |
| `sudo kextdev telemetry` | 溫度與計時器（唯讀） |
| `sudo kextdev install` | 把已安裝的 kext 部署到 EFI，下次開機生效 |

### llama.cpp

用 `-DGGML_VULKAN=ON -DGGML_METAL=OFF` 編譯。如果沒有 `glslc`，可以用 `tools/glslc-wrap`（以 glslangValidator 包裝，用 `GLSLANG` 指定路徑）。執行：

```bash
llama-completion -m model.gguf -ngl 99 -c 2048 -p "Hello"
```

`-c 2048`：預設的 32K context 會讓 compute buffer 超過 kext 單次 256 MiB 的上限。Mesa 補丁 0025 會回報這個上限，ggml 會自動切分權重，所以權重本身不受影響。

---

## 儲存庫結構

```
kext/PascalGPU/      kernel 驅動原始碼、建置腳本、Nouveau/NAK 產生的表格（gen/）
firmware/            韌體 SHA-256 清單、WPR 產生器、安裝腳本（不含任何韌體）
mesa/patches/        Mesa 25.2.8 的 25 個補丁（nvkmd/xnu 後端、macOS 建置、Metal WSI）
mesa/build-mesa.sh   套用補丁並建置 NVK
tools/               kextdev、EFI 部署、開機初始化、Vulkan 安裝、glslc 包裝器
userspace/           pascalgpuctl（初始化控制）、vkprobe / vkcube-host（測試程式）
tests/               nvpush_test、nvmulti_test
```

> 名稱說明：0.43 起 kernel 驅動也改名為 **PascalGPU**（`PascalGPU.kext`、bundle `org.pascalgpu.PascalGPU`、IOKit class `PascalGPU`），ABI 與 0.42（原名 PascalPost）相同。Mesa 與工具會先找 `PascalGPU`，找不到再找 `PascalPost`，所以舊 kext 仍可使用。boot-arg 仍是 `-ppost`。部署腳本會停用舊的 `PascalPost.kext` 條目，兩者不可同時啟用。

---

## 未來開發

依優先順序：

1. **放寬配置上限**：256 MiB / 1 GiB 限制了 context 長度與模型大小。
2. **效能**：
   - BO 放到 VRAM，需要 BAR1 對應與 copy engine 上傳；
   - 降低 state restore 與提交的成本。
3. **隔離**：把 fence 移到每個 client 自己的位址空間。
4. **Metal（研究階段）**：M0 可行性研究的結論是，要讓 GPU 出現在 Metal 裝置列表，需要：
   - 一個 `IOAccelerator` 子類 kext；
   - 一個 `/Library/GPUBundles` 下的 plugin。

   第一道關卡是：從 OpenCore 注入的 kext 不能 link SystemKC。compute、graphics、桌面整合各要數個月以上，而且有 library validation、跨 GPU 合成等結構性障礙。

   參考：[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver) 為 Turing 以後的 GPU 實作了 Metal plugin（建在 NVK 之上），kext 經由 AuxKC 載入而非 OpenCore 注入，證明這條路可行。該專案採 PolyForm Noncommercial 授權，本專案只參考其公開文件中的做法，不引用其程式碼。
5. **調頻**：在沒有 NVIDIA 簽章的 PMU 韌體之前做不到。

---

## 致謝

- **Stefano Mastrodonato** — 原始的 [PascalPost](https://github.com/ganzo-ok/Nvidia-GTX-1050-su-Tahoe-26.7.3)（MIT）。本專案的 kernel 驅動由它出發。原作完成了 GP107 在 macOS 上的 POST、copy engine、ACR 韌體鏈、GR golden context 與 compute 驗證，以 Dell XPS 15 9560 為參考機。本專案在此之上加入：
  - 原生 GPU VM 與 pushbuffer 提交；
  - 多程式共用與排程；
  - Mesa NVK 的 macOS 後端與 Metal WSI；
  - 開機自動初始化與可重現建置。
- **Nouveau** 與 **Mesa NVK/NAK** 開發者 — 硬體行為、韌體格式與 shader compiler 都建立在他們的公開成果上。
- **linux-firmware** — NVIDIA 為 Nouveau 釋出的簽章韌體。

## 授權

MIT，見 [LICENSE](LICENSE)，同時保留原作者的版權聲明。

本儲存庫**不包含**任何 NVIDIA 韌體，也不包含由韌體轉出的資料。這些都在使用者本機從 linux-firmware 產生，並受 `LICENCE.nvidia` 規範。

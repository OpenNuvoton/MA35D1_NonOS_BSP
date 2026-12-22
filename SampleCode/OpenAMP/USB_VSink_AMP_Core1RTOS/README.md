# MA35D1 USB Video Sink：Core1 FreeRTOS／1024×600

MA35D1 Cortex-A35 Core1 透過 HSUSBD Bulk OUT 接收 H.264 Annex-B 位元流，交由 VC8000 解碼與後處理（PP），再輸出至 **1024×600、24-bit 平行 RGB LCD**。這不是 MIPI／eDP 版本，也不是 UVC 攝影機或 USB 隨身碟。

**此目錄不是獨立可編譯的專案，仍需完整且版本相容的 MA35D1 Non-OS BSP。** 本次整理僅補充註解、文件與忽略規則，並修正 Eclipse 的過時建置輸出路徑；未更動通訊常數、面板時序、RTOS 設定、記憶體配置或執行邏輯。

## 目錄與檔案角色

| 路徑 | 用途 |
| --- | --- |
| `main.c` | 系統／UART16 初始化、OpenAMP 平台、RPMsg 測試端點及 RTOS 工作建立 |
| `usbd_main.c` | TIMER2、USB 初始化、USB 接收工作與環形緩衝區管理 |
| `usbd_video_sink.c`／`.h` | USB IRQ、EP1 DDMA、接收 API、緩衝區與實體位址設定 |
| `usbd_descriptor.c` | USB 裝置與 Bulk IN／OUT 描述元 |
| `video_task.c` | AUD 分幀、VC8000 解碼／PP、LCD 設定、監測與延遲取樣 |
| `port\` | Nuvoton OpenAMP 移植、共享資源表、端點協定與 IPI 設定 |
| `FreeRTOSConfig.h`／`FreeRTOS_tick_config.c` | FreeRTOS 組態、tick 與中斷支援 |
| `startup.S`／`irq_ctrl_gic.c`／`retarget.c` | 啟動碼、GIC 中斷控制與標準輸出轉接 |
| `gcc_arm.ld` | Core1 程式、資料、heap、stack 的連結位置 |
| `crc_table.c` | 保留的 CRC 查表來源；不是 H.264 分幀器 |
| `GCC\.project`／`GCC\.cproject` | **應匯入的 Eclipse CDT managed-build 工程** |
| `GCC\preferences.ini` | 既有晶片／除錯啟動設定，保留供原工作流程使用 |
| `host\usb_vsink_play.py` | Python／PyUSB 主機端檔案循環傳送工具 |
| `readme.docx`／`latency.txt` | 原有說明與歷史量測紀錄，原樣保留；不是本版效能保證 |

範例根目錄的 `.project` 沒有 C/C++ builder；請勿把它當成 `GCC\.project` 匯入。工程內部名稱仍是 `USB_VSink_AMP_Core1RTOS`，與其他解析度版本相同，請使用獨立 Eclipse workspace，避免同名工程衝突。

## 實際資料流與工作

```text
PC：H.264 Annex-B（含 AUD）
  -> USB EP1 OUT 0x01：每次最多 16 KiB DDMA
  -> Core1 USB 環形緩衝區：256 KiB，保留 1 byte 區分空／滿
  -> video task：每次取滿 4 KiB，複製至 256 KiB H.264 累積緩衝區
  -> 搜尋相鄰 AUD，取出完整 access unit（AU）
  -> VC8000 H.264 Decode + PP RGB888／DISPLAY 目的地
  -> DCU／1024x600 平行 RGB LCD

Core0 <-> Nuvoton AMP 共享資源表／rings <-> Core1 RPMsg 測試工作
```

USB ring 是 **Core1 內部**單一生產者／單一消費者緩衝區，不是 Core0／Core1 的 RPMsg ring。連續空間足夠時 DDMA 直接寫入 USB ring；接近尾端時先收進暫存區再跨界複製。讀取端仍會複製／搬移 H.264 資料，因此不是端到端 zero-copy。

`main()` 依序初始化系統與 AMP，建立 `CreateEpt`、`CmdTask`，呼叫 `usbd_init()` 與 `video_init()`，最後啟動 scheduler。`USBDMAIN`、`VIDEOTASK`、`CreateEpt`、`CmdTask` 為 idle+1；AMP Tx／Rx 工作者為 idle+2。FreeRTOS tick 與獨立 TIMER2 診斷時基均設定為 1000 Hz；TIMER8／9 用於 AMP IPI，不可混用。

接收 API 回傳 `0` 可能只是等待切片到期，DDMA 仍持有原緩衝區，必須使用**相同位址**重試。斷線／reset 後先停止 DDMA，再清除 USB ring；stream ID 與絕對 byte offset 讓 parser 丟棄跨連線的部分 AU，並避免混用舊時間戳。

## BSP、工具與建置

請維持下列相對位置，不要只複製本範例到新儲存庫根目錄：

```text
MA35D1_NonOS_BSP-master\
  Library\
    Arch\Core_A\
    Device\Nuvoton\MA35D1\
    StdDriver\
    DisplayLib\Include\       + libdisp.a
    VC8000Lib\Include\        + libvc8000.a
  ThirdParty\
    FreeRTOS-Kernel\
    AMP\openamp-1.5.0\        （含 libmetal-freertos）
  SampleCode\OpenAMP\USB_VSink_AMP_Core1RTOS_1024x600\
    GCC\
```

工程透過 `PARENT-4-PROJECT_LOC` 與 `${ProjDirPath}` 相對路徑引用外層 BSP；連結器使用 `-ldisp -lvc8000`，不是自動選擇 `libvc8000_RTOS.a`。請使用隨此 BSP 提供且 API 相符的函式庫，尤其是解碼輸出與 VSYNC callback 介面。

必要環境為支援既有 GNU ARM Eclipse／CDT 工程的 IDE（例如相容的 NuEclipse）、**AArch64 bare-metal** `aarch64-none-elf-` 工具鏈，以及 GNU Make／IDE build tools。不是 32-bit `arm-none-eabi-` 或 Linux `aarch64-linux-gnu-` 工具鏈。來源含 C11 `_Static_assert`，舊產生規則使用 `-std=gnu11`，匯入後請確認語言標準為 GNU C11 或相容版本。連結設定使用 `--specs=rdimon.specs`，工具鏈須包含相應標頭與 runtime；原工程未固定編譯器版本。

1. 在相容 IDE 選擇 **File > Import > General > Existing Projects into Workspace**，根目錄選本範例的 `GCC`；不要勾選複製工程，以免破壞 BSP 相對路徑。
2. 確認 linked resources 均可開啟、工具鏈前綴為 `aarch64-none-elf-`，啟用 `Release` 組態。builder 輸出目錄已由過時的 `ADC_Convert` 改為 `${ProjDirPath}/Release`。
3. 由 IDE 重新產生 managed makefiles 並完整重建。**不要直接使用現存 `GCC\Release`**：其 `User\subdir.mk` 含本機絕對路徑，且指向沒有 `_1024x600` 後綴的另一個範例；現有 `.bin`／`.elf` 不能當成本版的可重現建置結果。
4. 檢查新建置輸出中的來源路徑確實指向本範例，而非同名工程或其他解析度。預設產物名稱仍為 `USB_VSink_AMP_Core1RTOS.elf`／`.bin`，位於 `GCC\Release`。

完成 IDE 重新產生之後，若在其工具環境執行命令列建置，可由本範例目錄使用 `make -C .\GCC\Release all`。這不是可省略 IDE 產生步驟的獨立 Makefile 流程。

## Core0、記憶體與啟動前提

本目錄沒有完整的板級 loader、Linux DTS 或燒錄／啟動腳本，無法僅靠這些來源定義通用燒錄命令。Core0／bootloader 必須先完成適合該板的 DDR 與資源配置，再載入並啟動 Core1；不要把 `.bin` 誤當成可直接上電啟動的完整映像。

| 項目 | 來源中的設定 | 整合要求 |
| --- | --- | --- |
| Core1 程式區 | `gcc_arm.ld`：`0x88000000`，長度 `0x02000000`（32 MiB） | 依連結位址載入，與 Core0 使用範圍隔離 |
| AMP 資源表 | `OpenAMPConfig.h`：`0x84000000` | Core0 必須使用相同表格與 Nuvoton 描述元協定 |
| AMP Tx／Rx | 表格之後，各 `0x4000` bytes | 總保留量至少為 `sizeof(struct remote_resource_table) + 0x8000`，並符合平台對齊需求 |
| VC8000 pool | `0x8A800000`，長度 `0x02000000`（32 MiB） | 與程式、AMP、顯示區及 Core0 配置互不重疊 |
| 顯示 framebuffer | `DISP_BUFF_BASE = 0x8C800000` | 需依 DisplayLib／VC8000 實際配置保留；本範例只定義基址，不能從此推定完整保留大小 |
| IPI | Core1 收 TIMER9、送 TIMER8 | Core0 方向相反，並協調中斷與周邊所有權 |

若 Core0 跑 Linux，必須在相符的 DTS／啟動流程保留上述記憶體，避免核心分配或驅動同時使用 USB、VC8000、DCU、UART16、相關 timer／HWSEM。僅保留 DDR 不代表已完成驅動與中斷隔離。

外層 BSP 的 `SampleCode\OpenAMP\AMP_Core0RTOS\main.c` 可作為**啟動參考**：它從 `0x88000000` 呼叫 `RunCore1()`，並包含對應的 `eptA->B` Tx／`eptB->A` Rx。但該範例另有其他測試端點，不能據此宣稱已與本視訊版本完整驗證；Linux 端對應程式也未包含在本目錄。

`eptA->B`／`eptB->A` 目前執行接收量統計與隨機資料傳送，**不是視訊命令／狀態協定**。UART 的 `r` 只重建 AMP 端點工作，不會重置 USB、VC8000 或整個系統。

## 硬體設定

| 項目 | 本版來源設定 |
| --- | --- |
| LCD | 1024×600；pixel clock 51 MHz；H sync／front／back = 1／160／160；V sync／front／back = 1／23／12；正極性，`eDPIFmt_D24` |
| LCD 同步 | PG8 VSYNC、PG9 HSYNC、PG10 CLK、PK4 DEN |
| LCD 資料 | PI8–15 DATA0–7、PH0–7 DATA8–15、PC12–15 DATA16–19、PH12–15 DATA20–23 |
| UART16 | PK2 RX、PK3 TX，115200、8-N-1 |
| USB VBUS | PF15／HSUSB0_VBUSVLD |
| PP／framebuffer | PP 選 `VC8000_PP_F_RGB888`；DCU framebuffer API 選 `eFBFmt_A8R8G8B8`，不要把兩者當成同一設定 |

這些數值是程式設定，不是任意面板均相容的保證；供電、背光、板級接線與時脈初始化須依實際硬體確認。

## 主機端與 H.264 輸入

**先處理既有 PID 不一致，再嘗試傳送：**

| 設定來源 | VID | PID |
| --- | --- | --- |
| 韌體 `usbd_video_sink.h` | `0x0416` | `0x8888` |
| Python `host\usb_vsink_play.py` | `0x0416` | `0x5963` |

本次保留兩邊原值，避免擅自改變既有裝置介面。若使用此處原始韌體，請先將主機腳本 `TARGET_PID` 配成 `0x8888`；若維持既有 `0x5963` 裝置，則需有匹配該 PID 的韌體與驅動。腳本目前沒有 `--pid` 參數。

主機需 Python 3、PyUSB、可用的 libusb backend；Windows 還需為**正確 VID／PID 的裝置**安裝相容的 WinUSB 驅動。不要對無關裝置任意更換驅動。於主機準備環境：

```powershell
python -m pip install pyusb
```

輸入必須是 raw H.264 Annex-B，含 AUD（NAL type 9），以及可解碼所需的 SPS／PPS／IDR；不是直接傳 MP4。以下是準備 1024×600 測試素材的 FFmpeg 範例，主機須另有含 libx264 的 FFmpeg：

```powershell
ffmpeg -i .\input.mp4 -an -vf scale=1024:600 -c:v libx264 -pix_fmt yuv420p -bf 0 -x264-params "aud=1:repeat-headers=1" -f h264 .\output.h264
```

若已有 H.264 MP4，可用 FFmpeg 的 `h264_mp4toannexb` 與 `h264_metadata=aud=insert` bitstream filters 轉換；仍須確認編碼參數與 VC8000 相容。這裡不承諾任意 profile／level／碼率都可解碼。

完成 Core0 啟動、USB 枚舉、PID 與驅動配對後，在本範例目錄執行：

```powershell
python .\host\usb_vsink_play.py .\output.h264
```

腳本每次寫入最多 16 KiB，到檔尾後直接循環、不依影片 fps 節流，以 `Ctrl+C` 停止。parser 需看到**下一個 AUD**才提交目前 AU，也只在 USB ring 累積滿 4 KiB 時取資料，因此單次檔案結尾沒有完整 flush 語意；不要把 USB chunk 當成視訊 frame。

## 診斷與已知限制

- `H264_CACHED_INPUT` 預設 `1`：parser 使用 cached buffer，解碼前 clean 整個輸入配置並執行 DSB；設為 `0` 時使用 non-cache alias。這不改變 AMP 的 non-cacheable 共享區；不要刪除 cache maintenance 或混用別名。
- USB ring、H.264 累積緩衝區及 AU 上限常數均為 256 KiB，但 parser 還需容納下一個 AUD 與 4 KiB 讀取空間，不能宣稱完整 256 KiB AU 都可接受。溢位時丟棄部分串流並重新找 AUD。
- 解碼失敗會關閉並重建 decoder；診斷模式對 `remain` 記錄 NAL 資訊，之後仍移除整個已提交 AU，不會重新送出剩餘 bytes。
- `[MON]` 為約每 5 秒的成功解碼 AU／流量統計，不等於實際 LCD 掃出張數；`[PROF]` 是各階段 wall time，包含工作被搶佔的時間，不是純 CPU 週期。
- `[LAT]` 每秒最多取樣一次：T1 是含該 AU 尾端的 USB DDMA completion；T2 為送入 decoder 前；T3 是 decoder output callback 後的下一次 VSYNC **估計**。它不是主機端到面板發光的端到端量測，也不是精確的 frame identity 對應；時間戳逾期或跨連線時跳過樣本。
- UART `h` 查 heap、`g` 查 AMP buffer、`s` 查 AMP 統計、`z` 清 AMP 統計、`r` 重建 AMP 端點；`0`／`1` 關閉相應端點。**不要使用 `2`／`3`**：原有範本分支仍存在，但此版只有兩個端點，索引會越界。本次沒有改動該既有執行邏輯。
- 初始化若出現 platform／RPMsg／USB／顯示錯誤，應先排除設定問題；原程式不保證所有失敗路徑都安全停止，不應將範例視為具備完整錯誤恢復的產品。
- 原 `readme.docx` 的 2 MiB ring、720p／1080p 效能目標與 zero-copy 描述不全適用於本版；舊來源檔頭的 MIPI 說明也已依實際平行 RGB 設定更正。請以目前來源與本 README 的明確限制為準。

## GitHub 上傳範圍與授權

建議保留完整 BSP 目錄結構，或在目標儲存庫清楚提供**相同版本 BSP 的取得及還原方式**。單獨上傳本目錄只適合分享範例來源，不代表可直接 clone 後編譯。請一併確認外層 `.gitignore` 不會排除必要的共用檔案與函式庫。

本目錄 `.gitignore` 只排除 `GCC\Release`／`GCC\Debug` 自動產物、Eclipse workspace／本機 compiler discovery 與 Python bytecode；保留來源、`.project`／`.cproject`、linker script、`preferences.ini`、既有 Word 說明與 `latency.txt`（後者覆寫 BSP 的 `*.txt` 忽略規則）。既有產物**未刪除**。若檔案原本已被 Git 追蹤，新增忽略規則不會自動取消追蹤。

保留原始編碼與授權：程式新增註解使用 ASCII 英文，README 為 UTF-8 繁體中文；`usbd_main.c` 含非 UTF-8 位元組，本次未改寫。Nuvoton 版權、各檔案 SPDX、FreeRTOS、OpenAMP／libmetal 與主機腳本的 GPL-2.0-or-later 宣告均須保留。**不要將整個 BSP 擅自改標為 MIT／Apache 等單一授權**；公開散佈前另確認預編譯 `libdisp.a`／`libvc8000.a` 與第三方內容的再散佈條件。

此次僅準備本機檔案，未建立 Git 儲存庫、遠端、commit 或 push。尚需決定 GitHub 目標儲存庫與公開範圍，並完成 PID 配對、板級 Core0／loader／記憶體整合及實機驗證。整理環境未找到可用的 `aarch64-none-elf-gcc`、GNU Make 或 Python runtime，不能據此宣稱已編譯成功、已 USB 傳送或已量測畫面效能。

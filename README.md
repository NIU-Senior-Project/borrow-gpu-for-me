# borrow-gpu-for-me

`borrow-gpu-for-me` v1 是一套私有 GPU 共享叢集原型，包含持久化 Manager、
Node Agent 與 CLI。借用者可依 GPU 數量、vendor、型號、VRAM 與價格上限提交腳本；
節點以實際裝置 allocation 執行，提供可恢復的狀態、增量 logs、取消、artifact 下載
與 usage ledger。可選的 dev shell 另提供一次性 SSH grant、互動終端重接、動態租約
與即時／終態計費；獨立 Rust／GPUI Client 位於 sibling `borrow-gpu-for-me-gui`。

> **安全邊界：**v1 假設使用者及工作負載受到叢集管理者信任。CPU／RAM／PID／網路等
> 限制用來降低意外資源耗盡，**不把一般 Podman 容器及 GPU 存取宣稱為可抵抗敵意
> 原生程式的隔離邊界**。公開多租戶部署前，必須另行評估並驗證 GPU 相容的強隔離
> runtime。設計契約見 [`docs/architecture.md`](docs/architecture.md)。

## 元件

- **`bgfm-manager`**：使用者認證授權、節點 registry／heartbeat lease、排程、任務
  持久化、狀態輪詢、故障恢復、定價快照與 usage ledger。
- **`bgfm-node-agent`**：節點註冊、每節點專用憑證、GPU allocator、Job Supervisor、
  Podman/Fake backend、私有 logs 與 artifacts。
- **`bgfm`**：`login/logout/config`、batch job 管理，以及 `dev-shell/lease/billing`
  等命令；提交後可用 job ID 重新接入，dev shell 可重接自己仍在 `RUNNING` 的環境。

舊版手刻 HTTP／JSON、互動式 server、`/tmp/*.done` 狀態及未使用的 proto 已移除。
採用 cpp-httplib、nlohmann/json 與 OpenSSL；HTTP body framing、JSON escaping 及
常見 timeout 由明確元件負責。

## 建置與測試

需求：Linux、CMake >= 3.20、C++17 編譯器、OpenSSL development files、Git、Python 3。
CMake 會下載 pinned revisions 的 HTTP/JSON/test dependencies。

```bash
sudo apt-get install -y build-essential cmake git libssl-dev python3  # Debian/Ubuntu
cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

真正的三執行檔端到端驗收（使用明確標示的 Fake backend）：

```bash
python3 scripts/acceptance.py --build-dir build
```

此腳本會驗證註冊、idempotent submit、logs、artifact hash、usage、跨使用者隔離、
非零 exit、timeout、cancel、drain、CLI run、乾淨關機與 Manager 重啟後的持久紀錄。
Fake backend **沒有**執行容器，也不代表實體 GPU 驗證通過。

## 一鍵部署新的 Manager＋GPU Node

準備一份不含 token 的拓樸與已確認 host key 的管理 SSH alias，即可部署專用帳號、rootless Podman、SSH、systemd 與初始身分：

```bash
cp config/deployment.example.json /secure/path/cluster.json
$EDITOR /secure/path/cluster.json
python3 scripts/deploy_cluster.py --topology /secure/path/cluster.json --client-user alice
```

私有 token 保存在 controller 的 `0700` state 目錄，不會進入 topology、一般 log 或命令列。請先閱讀 **[一鍵部署指南](docs/deployment.md)** 的系統必要條件、網路政策與真實 GPU 驗收界線。此入口用於全新的一 Manager＋一 Node，不會自動接管現有 BGFM 部署。

## 快速啟動開發用 Fake 節點

1. 複製 `config/manager.example.json`、`config/node.fake.example.json` 到 repo 外的
   私有目錄，並將所有 `REPLACE_...` 換成獨立高強度秘密；node 的 `join_token` 必須
   與 Manager 相同。設定檔權限設為 `0600`。
2. 分別啟動：

```bash
./build/bgfm-manager --config /secure/path/manager.json
./build/bgfm-node-agent --config /secure/path/node.fake.json
```

3. 用管理者核發的使用者 Token 登入一次，之後直接查詢與提交：

```bash
read -rsp 'User token: ' BGFM_LOGIN_TOKEN; echo
printf '%s\n' "$BGFM_LOGIN_TOKEN" | \
  ./build/bgfm login --manager http://127.0.0.1:8080
unset BGFM_LOGIN_TOKEN

./build/bgfm config show
./build/bgfm nodes
./build/bgfm submit --file batch/hip.sh --image fake:latest \
  --timeout 60 --max-price 0
./build/bgfm jobs
./build/bgfm status JOB_ID
./build/bgfm logs JOB_ID --follow
./build/bgfm artifacts JOB_ID
./build/bgfm download JOB_ID result.txt --output result.txt
./build/bgfm usage JOB_ID
```

`submit` 不等待完成；可用 `wait JOB_ID` 或之後重接。`run` 則提供提交、logs、等待
的完整流程。可用 `--idempotency-key` 安全重試提交；同 key 不同內容會回 409。

### 互動式 dev shell

節點管理者必須先依 [`docs/operations.md`](docs/operations.md) 啟用專用 SSH 帳號與
`dev_shell` capability。使用者在本地安裝 `ssh`／`ssh-keygen`，使用 digest-pinned image：

```bash
IMAGE='docker.io/rocm/dev-ubuntu-22.04@sha256:REPLACE_WITH_A_VERIFIED_FULL_DIGEST'
./build/bgfm dev-shell --image "$IMAGE" --timeout 1800 --max-price 0
# 離開 SSH 不會停止容器；使用上次輸出的 job ID 重接同一環境
./build/bgfm dev-shell JOB_ID
./build/bgfm lease JOB_ID --seconds 3600   # 設定伺服器收到更新後的剩餘授權秒數
./build/bgfm billing JOB_ID               # 即時預估或終態 ledger
./build/bgfm cancel JOB_ID                # 提前結束、撤銷 grants、釋放 GPU
```

`--timeout` 是初次授權時間，不能超過節點公告的絕對最長期限。每次開啟／重接都會在
`0700` 的本機暫存目錄產生新的短效 Ed25519 金鑰，使用 strict host-key checking；
private key 與 user token 不會放入 container。每個 job 僅保留一個未消費 grant；新 grant
會撤銷前一個，驗證成功後即刪除，但已建立的 SSH 工作階段可持續到租約截止或取消。
縮短或延長租約不會改變 dispatch 單價快照，也不允許 Client 修改已執行秒數或帳本；一般
batch job 不能申請 shell grant。Node 不接受未啟用 dev shell 的排程；Manager 只將這類
工作派給公告支援且期限足夠的節點。授權關閉、forced entry 與取消／終態使用同一個 job
鎖，重啟及 pruning 也會先清理殘留授權。

### Client 設定與 dotfiles

Client 設定統一由 `bgfm` 寫入 `${XDG_CONFIG_HOME:-$HOME/.config}/bgfm/config.json`，
**不需要也不應手動編輯 JSON**。目錄權限為 `0700`、檔案為 `0600`；`login` 從 stdin
接收 token，不把秘密放進命令列參數，`config show` 只顯示 `token_configured`，不輸出 token。

```bash
./build/bgfm config path                       # 顯示實際設定路徑
./build/bgfm config set --manager https://gpu.example.com
./build/bgfm logout                            # 移除整份 client config 與 token
```

Dotfiles 若要使用 symbolic link，請連結整個 `bgfm` 目錄，不要連結會被 atomic write
置換的個別檔案；含 token 的 `config.json` 不應提交到公開版本庫。CI 或一次性工作仍可
用 `BGFM_MANAGER_URL`、`BGFM_TOKEN`、`--manager`、`--token-file` 暫時覆寫，但日常使用不必設定。

Manager／Node 的保護設定則屬於服務部署，仍由 systemd 從 `/etc/bgfm/` 讀取，不會混入
個人 client dotfiles。

## 執行實體 GPU

一般 batch 生產節點只需安裝相容的 GPU driver、rootless Podman 及對應 container device
integration，不需要 SSH/SCP/NVCC。只有啟用可選 dev shell 的節點才需要部署 sshd；
container 內仍不安裝 sshd，host forced command 直接執行固定 argv 的 `podman exec`。

1. 使用 `config/node.podman.example.json`。
2. 若提供 `devices`，必須精確設定每個穩定 ID、vendor、型號、VRAM 與 AMD render node；
   未提供時由 agent 做 best-effort 偵測，異質或正式環境建議明確設定。
3. 預設範例要求 rootless、digest-pinned image 及 registry prefix allowlist。
4. Podman 傳 argv，不透過 host shell；script 以 `/work/job.sh` 掛載載執行。預設
   `--network none`、drop capabilities、read-only root、no-new-privileges、CPU／RAM／PID
   限制及精確裝置映射。
5. 將一般檔案寫到 `/work/artifacts/<name>`；完成後用 `artifacts`、
   `download` 擷取。下載會再次驗證 SHA-256。

目前實機硬體驗收步驟與平台限制見 [`docs/operations.md`](docs/operations.md)。
不依賴 CUDA/HIP 範例即視為對應硬體已測試。

## 狀態與失敗語意

狀態為 `QUEUED`、`DISPATCHING`、`RUNNING`、`SUCCEEDED`、`FAILED`、`CANCELED`、
`TIMED_OUT`、`LOST`。結構化 error 區分工作失敗、queue deadline、執行超時及節點失聯。
不存在的 job 回 404，不會無限回 202。每個終態都保存時間與可用的 artifact metadata。

Node 在 heartbeat lease 到期後不會被當作 online；`drain` 可停止新工作但保留既有
工作。Dispatch 回應不明時，Manager 會向原節點查證，不會立即跨節點重跑同一工作。
取消會先持久化 `cancel_requested`，再與 Node 對帳；`CANCEL_NOT_CONFIRMED`／503 表示
Node 確認仍在等待，不代表取消意圖遺失。這段期間背景 poll 會重試取消，dev shell 不再
簽發 grant 或接受租約變更，直到收到終態。

## 價格與 usage

- 價格為整數 **micro-units/hour** 與三字母 currency，不使用浮點金額。
- `--max-price` 為借用者接受的最高時價；預設 0，只會選免費節點。
- 調度時保存價格快照，之後改價不影響既有工作。
- `usage` 記錄 `RUNNING` 毫秒數與向上取整的預估成本，不包含排隊時間；公式為
  `ceil(billable_runtime_ms * unit_price_micros_per_hour / 3600000)`。
- `billing JOB` 對 `RUNNING` 工作提供同一公式的 `live_estimate`，終態則以持久
  `terminal_ledger` 為準；若終態帳本曾寫入中斷，會明確回報 `terminal_provisional` 並由
  Manager 啟動／背景流程補齊，不假稱最終帳本。開發環境保留最近 64 筆租約異動供核對。
- Ledger 是可稽核的使用量預估，**不是金流結帳系統或不可否認證明**。

## 認證、TLS 與設定

使用者 Token、叢集 join token、每節點 credential 是不同秘密；不同使用者的 job、
logs、usage、artifacts 皆以 owner scope 授權，跨使用者查詢回 404。Node API 只接受
該節點專用 credential，不接受使用者 Token。

程式預設僅允許 loopback 明文 HTTP。非 loopback 的明文 listener 會拒絕啟動；
生產環境應將服務 bind 在私有介面，經可信 HTTPS reverse proxy 對外，並限制內部
網段，而不是把明文 8080／8081 直接暴露公網。更動此限制需要明確的
`allow_insecure_remote_http=true`，不代表安全建議。

## 文件

- [`api/openapi.yaml`](api/openapi.yaml)：v1 Manager API contract。
- [`docs/architecture.md`](docs/architecture.md)：信任、資源、狀態、儲存及計費語意。
- [`docs/operations.md`](docs/operations.md)：部署、Podman 與硬體驗收。
- [`docs/verification.md`](docs/verification.md)：實際測試與硬體能力紀錄。
- [`docs/rework-checklist.md`](docs/rework-checklist.md)：三階段重作驗收表。

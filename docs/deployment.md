# 一鍵部署新的 Manager＋GPU Node

`scripts/deploy_cluster.py` 從一台管理工作站完成 Release 編譯、二進位上傳、專用帳號、rootless Podman、SSH forced command、systemd、初始身分、服務啟動與 Node 註冊。目標是**全新的一個 Manager＋一個 Node**；兩者可以是同一台 Linux 主機或不同主機。

這不是互動式設定精靈，而是「一份不含秘密的拓樸＋一條命令」。SSH alias、IP／DNS、實際 GPU 與網路政策必須先由管理者確認。

## 必要條件

管理工作站：Linux、Python 3.9+、CMake／C++ 編譯環境、OpenSSL 開發套件、`ssh` 與 `scp`。

每台目標主機：systemd Linux、Python 3、管理者 `sudo`、`useradd`／`usermod`（shadow）、`runuser`／`setpriv`（util-linux）。Node 另需 Podman、OpenSSH server、user D-Bus、rootless user namespace／subordinate ID 支援，以及對應的 GPU driver。AMD rootless dev shell／job 使用 `keep-groups`，因此需要 **Podman 4.3+**；NVIDIA 需另外完成可供專用 UID 使用的 CDI driver/runtime 設定。

發行版套件請先安裝。例如 Arch 可安裝 `podman openssh dbus`，Debian／Ubuntu 可安裝 `podman openssh-server dbus`。套件庫、GPU driver、防火牆及憑證政策由各站管理者決定；部署工具不會擅自更換 driver、發行版套件或網路路由。

在 `~/.ssh/config` 為每台主機指定可執行 sudo 的 SSH alias，並先用正常 `ssh HOST_ALIAS` 登入確認 host key。工具只使用既有的 `known_hosts`／SSH agent，且強制 `StrictHostKeyChecking=yes`；**沒有 `ssh-keyscan`，不會把首次連線當作信任建立**。必要時可在終端輸入遠端 sudo 密碼，但建議 SSH 本身使用金鑰登入。

Node 的 effective OpenSSH `StrictModes` 必須為 `yes`。部署只新增／更新專用帳號的 Match 區段，**不改全域 StrictModes**。若原機管理者關閉它，部署會停止並要求管理者檢查 SSH 政策。一般 service 使用 reload；socket activation 由後續新連線載入驗證後的規則；disable／enable／reload 失敗時會還原原 SSH 檔案，並處理 activation rollback。

## 1. 建立拓樸

```bash
cp config/deployment.example.json /secure/path/cluster.json
chmod 0600 /secure/path/cluster.json
$EDITOR /secure/path/cluster.json
```

至少替換這些值：

- `manager.ssh_host` 與 `node.ssh_host`：剛才已驗證的管理 SSH alias，不是 BGFM 給使用者連線的 shell alias。
- 兩個 `service_user` 都應填**尚未存在的新專用帳號**，例如 `bgfm-manager` 與 `bgfm-shell`。不要填一般登入帳號或 `daemon` 等系統帳號；工具只重用同 deployment 的 root-owned 帳號／UID 紀錄與獨立 `/home/NAME`，不會默默鎖住或改變既有帳號。
- `manager.advertised_url`：Node 和 client 都能連線的 Manager HTTP(S) origin。
- `node.callback_url`：Manager 能連線的 Node HTTP(S) origin；不能是另一台機器的 loopback。
- `manager.bind_host`／`node.bind_host`：服務在該主機實際監聽的 IP；`0.0.0.0` 可用於本機 health check，但不能直接當作對外 URL。
- `node.devices`：實際 GPU ID、vendor、完整 model、memory 與 `/dev/...` device。工具不會把 CPU 或隨意填的裝置自動偽裝成 GPU。AMD 會檢查服務 UID 對 `/dev/kfd` 與指定 render node 的實際讀寫權限；必要時加入 device 所屬的 `render`／`video` supplementary group，不加入 `root`。若裝置是其他受限 group，先由管理者設定 vendor 支援的 udev／ACL 政策。
- `node.dev_shell.ssh_host`：client 實際連接的 SSH hostname。
- `node.images`：要預先下載、符合 `allowed_image_prefixes` 且含完整 `@sha256:...` 的 image；空陣列表示不預先下載。
- `users`：初始使用者 ID 與角色。**不要手動貼 token，也不要把產生的秘密存回 topology。**

若是同機部署，可對兩個 role 使用相同 SSH alias，但使用不同的服務帳號。Manager 可使用 loopback bind／URL，Node callback 也使用該主機的 loopback；分機時不能把 loopback 當作跨主機連線。

預設拒絕非 loopback 的明文 HTTP。內部網路若確定沿用這種模式，Manager 與 Node 都要明確設定 `allow_insecure_remote_http: true`。工具的 `false` 範例在填入遠端明文 URL 後也必須相應修改。公網正式環境應使用可信憑證的 HTTPS 入口；本工具不自動配置 DNS、憑證或 reverse proxy。

## 2. 一條命令部署

```bash
python3 scripts/deploy_cluster.py \
  --topology /secure/path/cluster.json \
  --client-user alice
```

預設使用獨立的 `build-deploy/`，不會重設日常開發的 `build/`。要重跑剛完成的 Release build：

```bash
python3 scripts/deploy_cluster.py \
  --topology /secure/path/cluster.json \
  --build-dir build --skip-build \
  --client-user alice
```

二進位是在本機編譯並上傳的，不是跨架構編譯器。若遠端 OS／CPU／動態函式庫不相容，部署會在遠端 executable preflight 停止。

Node 預載大型 image 可能需要一些時間。過程中 `sudo` 可在控制者的 tty 詢問密碼。只有 `--client-user` 明確指定時，工具才會在結尾透過 stdin 為本機 `bgfm login`；不提供這個參數就不改寫現有 client 登入。

## 產生什麼、如何重跑

私有 controller state 預設在：

```text
${XDG_STATE_HOME:-~/.local/state}/bgfm/deployments/NAME/
├── secrets.json      # 0600：join/user tokens，絕不列於一般 log
└── inventory.json    # 0600：不含認證 token 的已註冊 Node 摘要
```

也可用 `--state-dir /absolute/private/path` 指定其他 `0700` 目錄。請備份該目錄，但不要提交 git 或貼到對話。遺失它時，工具會拒絕用新 token 覆蓋已管理的服務；不要直接刪除 Manager／Node state 來「修復」，需先規劃身分與 job 恢復。

遠端使用 `/usr/local/bin/bgfm-{manager,node-agent}`、`/etc/bgfm/{manager,node}.json`、`/var/lib/bgfm/{manager,node}`。設定檔由 root 擁有，服務帳號只能讀取，token 不能由服務帳號自行修改。Node 使用指定專用帳號的實際 UID 設定 `/run/user/UID` 與 D-Bus，**不會誤用 `/run/user/0`**。

重跑會沿用 secrets，讀取 Node 自己的持久 identity，不重新簽發 client token。下列情況會**拒絕停止／覆蓋服務**：

- Manager 或 Node 仍有 QUEUED／DISPATCHING／RUNNING 等非終態 job。
- 現有 unit 沒有相同 deployment 的管理標記，或服務帳號被換掉。
- 設定中的舊 join/user token 與 private state 不一致。
- 新目標已有非本工具的 state 或正在監聽的 HTTP service。

因此工具不會自動接管或破壞既有的手工／舊版正式部署，也不會為了清排程取消工作。安裝階段 Manager 先停止 admission，Node 安裝完才先啟 Manager、再啟 Node。失敗時會指出遠端 role／階段；啟動 health 失敗會停止該新服務並輸出經 token redaction 的近期 journal。

## 部署後使用

若已使用 `--client-user alice`，直接執行：

```bash
./build-deploy/bgfm nodes
./build-deploy/bgfm jobs
./build-deploy/bgfm dev-shell --image '完整 digest image' --timeout 1800 --max-price 0
```

`dev-shell` 的 `timeout` 不能超過該 Node 的 `max_session_seconds`。既有 RUNNING shell 可直接在自己的終端重接，不需要 GUI：

```bash
./build-deploy/bgfm dev-shell JOB_ID
./build-deploy/bgfm lease JOB_ID --seconds 1800
./build-deploy/bgfm cancel JOB_ID
```

未執行 `--client-user` 時，可由該部署的私有 state 讀取相應 user token，透過 stdin 登入；不要把 token 寫入命令列：

```bash
STATE="$HOME/.local/state/bgfm/deployments/example-gpu-cluster/secrets.json"
python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["user_tokens"]["alice"])' "$STATE" \
  | ./build-deploy/bgfm login --manager 'https://gpu.example.com'
```

登入成功後 token 由既有 `~/.config/bgfm/config.json` 的 `0600` 機制保存；一般操作不必再碰 `secrets.json`。

## 驗收界線

部署結尾只驗證 Manager ready、Node health／heartbeat registration、設定 GPU inventory、dev-shell endpoint 與 host public key fingerprint。這**不等於**：

- 真實 HIP／CUDA kernel 成功；
- GPU driver／render device 實際執行正確；
- 新建 job 的容器程式與互動 SSH 成功；
- token 隔離、租約到期或 grants 清除已在此新叢集做完整驗收。

仍須使用 `docs/verification.md` 的真實裝置驗收程序，並遵守租約、image digest 與秘密處理規範。SSH 登入成功本身也不能替代真實 GPU 計算驗收。

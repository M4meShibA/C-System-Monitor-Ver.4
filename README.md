# C System Monitor Ver.4

[![tests](https://github.com/M4meShibA/C-System-Monitor-Ver.4/actions/workflows/tests.yml/badge.svg)](https://github.com/M4meShibA/C-System-Monitor-Ver.4/actions/workflows/tests.yml)

Windows環境のシステムリソースをC言語でリアルタイム取得し、TCP通信を介してPythonへ送信、Streamlitで可視化するシステム監視ダッシュボードです。

C言語によるWindows APIを利用したシステム情報取得から、TCPソケット通信、Pythonによるデータ処理、Streamlitによる可視化までを一貫して実装しています。

本プロジェクトはAIとのペアプログラミングを通じて開発し、実装後にコードレビューを行っています。レビューで見つかった課題のうち主要なものは改修済みで、残っている課題は[Known Limitations](#️-known-limitations)にまとめています。

📘 このコードを読み解くための**無料の教材**(ワークシート)も公開しています。詳しくは[読み解きワークシート](#-読み解きワークシート無料)をご覧ください。

---

## 📌 Overview

本システムでは、Windows PC上で動作するC言語の監視コアが以下の情報を定期的に取得します。

- CPU使用率
- メモリ使用率
- ディスク使用率
- ネットワーク受信速度
- ネットワーク送信速度
- プロセスごとのメモリ使用量(TOP 10ランキング)
- しきい値超えのアラート(CPU / メモリ / ディスク)

監視コアはDashboardの接続有無に関係なく常時計測してCSVに記録し、接続中のクライアントにはTCPでリアルタイム配信します。Python側で受信・蓄積したデータをStreamlit Dashboardで可視化します。

---

## 🖼️ Screenshots

![Overview](docs/screenshot-overview.png)
![Resource graphs](docs/screenshot-graphs.png)
![Process ranking](docs/screenshot-process-chart.png)

---

## 🏗️ Architecture

```text
┌──────────────────────────────────────────────┐
│                 Windows PC                   │
│                                              │
│  ┌────────────────────────────────────────┐  │
│  │  C System Core                         │  │
│  │                                        │  │
│  │  Windows API                           │  │
│  │   ├─ CPU                               │  │
│  │   ├─ Memory                            │  │
│  │   ├─ Disk                              │  │
│  │   ├─ Network                           │  │
│  │   └─ Process                           │  │
│  │                                        │  │
│  │  Measurement Loop (always running)     │  │
│  │  CSV Logging (logs/*.csv)              │  │
│  │  Error Log (logs/error.log)            │  │
│  │  Alert Detection (70% / 90%)           │  │
│  │  Process Ranking (Top 10)              │  │
│  │  TCP Server (select, max 8 clients)    │  │
│  └────────────────┬───────────────────────┘  │
│                   │                          │
│                   │ TCP / NDJSON             │
│                   ↓                          │
│  ┌────────────────────────────────────────┐  │
│  │  Python Live Monitor                   │  │
│  │                                        │  │
│  │  Socket Receive                        │  │
│  │  JSON Decode                           │  │
│  │  Data Validation                       │  │
│  │  Thread / Lock                         │  │
│  │  In-memory History (max 300)           │  │
│  └────────────────┬───────────────────────┘  │
│                   │                          │
│                   ↓                          │
│  ┌────────────────────────────────────────┐  │
│  │  Streamlit Dashboard                   │  │
│  │                                        │  │
│  │  CPU / Memory / Disk     (from TCP)    │  │
│  │  Network RX / TX         (from TCP)    │  │
│  │  Process Ranking         (from CSV)    │  │
│  │  Historical Logs         (from CSV)    │  │
│  │  Alert History           (from CSV)    │  │
│  │  Plotly Visualization                  │  │
│  └────────────────────────────────────────┘  │
│                                              │
└──────────────────────────────────────────────┘
```

※ Process Ranking / Historical Logs / Alert History は、TCPではなくC側が書き出したCSV(`logs/`)をStreamlitが直接読み込みます。

---

## ✨ Features

### 1. Real-time System Monitoring

C言語でWindows APIを利用してシステムリソースを取得します。

- **CPU**: `GetSystemTimes()` の値を計測ごとに保存し、前回の計測との差分からCPU使用率を計算します(計測のために毎回1秒待つ必要がありません)
- **Memory**: `GlobalMemoryStatusEx()` を利用してメモリ使用率を取得します
- **Disk**: `GetDiskFreeSpaceExA()` を利用してCドライブのディスク使用状況を取得します
- **Network**: `GetIfTable()` を利用して、稼働中のネットワークインターフェース(ループバックを除く)の送受信バイト数を取得し、前回の計測との差分を経過時間で割ってKB/sにします。`GetIfTable()`のカウンタは32bitで4GBごとに一周するため、インターフェースごとに前回値を保持して差分だけを64bitの合計に足し込み、一周しても値が飛ばないようにしています(JSON・CSVのキー名は`network_rx_kbps` / `network_tx_kbps`ですが、単位はKB/sです)

### 2. Process Monitoring

Windows上で動作しているプロセスを列挙し、プロセスごとのメモリ使用量を取得します。

取得には以下のWindows APIを利用しています。

- `CreateToolhelp32Snapshot()`
- `Process32First()`
- `Process32Next()`
- `OpenProcess()`
- `GetProcessMemoryInfo()`

メモリ使用量の多いプロセスをTOP 10ランキング形式で取得します。これにより、システムリソースを大量に消費しているプロセスを確認できます。

- メモリ使用量にはワーキングセットサイズ(`WorkingSetSize`)を使用します
- プロセスは必要最小限の権限(`PROCESS_QUERY_LIMITED_INFORMATION`)で開くため、取得できないプロセスが少なくなっています。それでもアクセスできないプロセスはスキップします(取得数・スキップ数はコンソールに表示)
- 並べ替えには`qsort()`を使用しています
- 対象は最大1024プロセスです
- ランキングは計測5回に1回更新され、`logs/process_ranking.csv`に追記されます
- プロセス名に`,`や`"`が含まれていても列がずれないよう、CSVのエスケープ(RFC 4180)を行っています

### 3. TCP Socket Communication

C側がTCPサーバー、Python側がクライアントとして、TCPソケット(既定は`127.0.0.1:5000`)で通信します。TCPで送信するのはCPU・メモリ・ディスク・ネットワークの計測値で、送信データにはNDJSON形式を採用しています。プロセスランキングはTCPでは送信せず、CSV経由でDashboardに渡します。

```json
{"timestamp":"2026-09-01 12:00:00","cpu":21.4,"memory":58.2,"disk":71.3,"network_rx_kbps":120.5,"network_tx_kbps":32.8}
```

NDJSONを採用することで、ストリームとして継続的にデータを送信できます。

### 4. Multiple Clients with select()

C側はシングルスレッドのまま`select()`でソケットを監視し、計測の待ち時間のあいだに接続の受け付けと切断の検知を行います。

- 最大8クライアントまで同時に接続でき、計測値は接続中の全クライアントに配信されます
- クライアントが接続した時点で、直近の計測値をすぐに送信します(次の計測まで待たせません)
- 切断は`recv()`が0を返した時点で検知するため、次回の送信を待たずにすぐ気づけます
- 受信を止めたクライアントがいても計測が止まらないよう、送信にタイムアウト(3秒)を設定し、タイムアウトしたクライアントは切断します

### 5. Robust TCP Transmission

TCPでは1回の`send()`ですべてのデータが送信されるとは限らないため、C側では`send_all()`を実装しています。

```c
static int send_all(SOCKET socket, const char *data, int length);
```

これにより、送信途中でデータが分割された場合にも対応しています。

### 6. Continuous Monitoring & Reconnection

計測とTCP通信を分離しているため、Dashboardが切断・再起動しても、C側は計測とCSV記録を続けます。Dashboardが再接続すれば、そのまま配信が再開されます。Python側でも接続エラー発生時に再接続を試行します。

```text
Dashboard → Disconnect → C Core (計測・CSV記録は継続) → Dashboard restart → Reconnect
```

### 7. Error Logging & Graceful Shutdown

- C側のエラーはコンソールに表示するとともに、日時付きで`logs/error.log`に追記されるため、後から発生履歴を確認できます
- `logs/`フォルダが存在しない場合は起動時に自動で作成します
- `Ctrl+C`で停止すると、ソケットを閉じてから終了します
- 計測値の読み取りに失敗した回はスキップして記録し、監視自体は続行します

### 8. Configuration

ホスト・ポート・計測間隔は環境変数で変更できます(未設定なら既定値を使用。不正な値はエラーログに記録して既定値で起動します)。

| 環境変数 | 内容 | 既定値 |
|---|---|---|
| `MONITOR_HOST` | 待ち受けアドレス | `127.0.0.1` |
| `MONITOR_PORT` | TCPポート番号 | `5000` |
| `MONITOR_INTERVAL_MS` | 計測間隔(ミリ秒、1000〜3600000) | `10000` |

```powershell
$env:MONITOR_PORT = "5050"
$env:MONITOR_INTERVAL_MS = "5000"
.\build\monitor.exe
```

※ 現時点ではPython側の接続先は固定のため、ホスト・ポートを変える場合はPython側も合わせて変更してください。

### 9. Alert Detection

C側が計測のたびにCPU / メモリ / ディスクの使用率をしきい値と比べ、レベルが変わったときだけ`logs/alert_log.csv`に記録します(悪化したときも、回復したときも記録)。

| レベル | 条件 |
|---|---|
| NORMAL | 70%未満 |
| WARNING | 70%以上 |
| CRITICAL | 90%以上 |

- 毎回記録するのではなく「変化したとき」だけ記録するので、高負荷が続いても同じアラートが大量に並びません
- 回復の判定にはヒステリシス(5ポイント)を入れています。たとえばWARNINGからNORMALに戻るのは69%ではなく65%未満になったときです。70%前後を行き来する値でアラートが何度も出るのを防ぐためです
- しきい値は`main.c`の`ALERT_WARNING_THRESHOLD` / `ALERT_CRITICAL_THRESHOLD`と`dashboard.py`の`WARNING_THRESHOLD` / `CRITICAL_THRESHOLD`で定義しています(両方そろえる必要があります)

### 10. Thread-safe Data Management

Python側ではバックグラウンドスレッドを利用してTCP通信を行っています。共有データへのアクセスには`threading.Lock()`を使用しています。

```python
with self.lock:
    self.data.append(record)
```

これにより、通信スレッドとDashboard側から同時にデータへアクセスする場合の競合を防止しています。

### 11. Real-time Dashboard

Streamlitを利用して監視データをリアルタイム表示します。Dashboardでは以下を確認できます。

- CPU / Memory / Disk / Network RX / Network TX
- 現在値・平均値(直近最大300件)・ステータス(WARNING: 70%以上 / CRITICAL: 90%以上)
- 時系列グラフ・ネットワークグラフ
- プロセスランキング
- 過去ログ
- アラート履歴(各項目の現在のレベル、アラート件数、新しい順の一覧)

ライブ表示は10秒ごとに自動更新されます。

---

## 📊 Visualization

Plotlyを利用してシステムリソース(CPU / Memory / Disk)を時系列グラフとして表示します。ネットワークについても、Network RX / TXを別グラフとして表示します。

---

## 🗂️ Project Structure

```text
C System Monitor Ver.4
│
├─ build/
│   └─ monitor.exe
│
├─ docs/
│   ├─ yomitoki-c-system-monitor.pdf  (読み解きワークシート)
│   ├─ screenshot-overview.png
│   ├─ screenshot-graphs.png
│   └─ screenshot-process-chart.png
│
├─ logs/                       (C側が起動時に自動作成)
│   ├─ system_monitor.csv      (C側が追記)
│   ├─ process_ranking.csv     (C側が追記)
│   ├─ error.log               (C側が追記)
│   └─ alert_log.csv           (C側が追記)
│
├─ python/
│   ├─ dashboard.py
│   └─ live_monitor.py
│
├─ src/
│   └─ main.c
│
├─ tests/
│   ├─ test_core.c             (C側の計算・判定・CSV・送信)
│   ├─ test_monitor.py         (ビルドと、実際に動かすテスト)
│   └─ test_live_monitor.py    (Python側の受信)
│
└─ README.md
```

---

## 🛠️ Technologies

### C / Windows

| Technology | Purpose |
|---|---|
| C | System monitoring core |
| Win32 API | Windows system information |
| Winsock2 | TCP communication (`select()`による多重化) |
| PSAPI | Process memory information |
| Toolhelp32 | Process enumeration |
| IP Helper API | Network statistics (`GetIfTable`) |
| GCC / MinGW | Compilation |

### Python

| Technology | Purpose |
|---|---|
| Python | Data processing / monitoring |
| Socket | TCP communication |
| JSON | Data serialization |
| Pandas | Data processing |
| Streamlit | Dashboard |
| Plotly | Visualization |

---

## 📁 Log Data

システム監視データはCSVとして保存されます(C側が追記。`logs/`フォルダは起動時に自動作成されます)。

**`logs/system_monitor.csv`**(計測ごとに1行)

```text
timestamp,cpu_usage,memory_usage,disk_usage,network_rx_kbps,network_tx_kbps
```

**`logs/process_ranking.csv`**(計測5回に1回、TOP 10の10行)

```text
timestamp,rank,pid,process_name,memory_mb
```

**`logs/error.log`**(C側のエラー履歴)

```text
[2026-09-01 12:00:00] Failed to get disk information.
```

**`logs/alert_log.csv`**

(レベルが変わったときに1行)

```text
timestamp,metric,level,previous_level,value
2026-09-01 12:00:00,CPU,WARNING,NORMAL,73.52
2026-09-01 12:03:20,CPU,NORMAL,WARNING,58.10
```

---

## 🚀 Setup

### Requirements

- Windows 10 / 11
- Python 3.x
- GCC / MinGW(MinGW・MinGW-w64のどちらでもビルドできます)
- Streamlit

### 1. Clone

```bash
git clone https://github.com/M4meShibA/C-System-Monitor-Ver.4.git
cd C-System-Monitor-Ver.4
```

### 2. Install Python packages

```bash
pip install streamlit pandas plotly
```

## 🔨 Build C Program

プロジェクトルートで、出力先のフォルダを作成します(初回のみ。`logs/`は実行時に自動作成されます)。

```powershell
New-Item -ItemType Directory -Force build
```

続けて、以下を実行します。

```bash
gcc src/main.c -o build/monitor.exe -lpsapi -lws2_32 -liphlpapi
```

## ▶️ Run

**Terminal 1 — C System Core**

```bash
.\build\monitor.exe
```

C側がTCP Server(既定は`127.0.0.1:5000`)として起動し、すぐに計測とCSV記録を始めます。停止するときは`Ctrl+C`を押します。

**Terminal 2 — Streamlit Dashboard**

```bash
streamlit run python\dashboard.py
```

ブラウザからDashboardへアクセスします。

どちらもプロジェクトルートで実行してください(`logs/`を相対パスで参照するため)。

---

## 🧪 Test

プロジェクトルートで実行します(GCCとPythonだけで動き、追加のパッケージは不要です)。GitHubにpushしたときも、Windows上で自動で動きます。

```bash
python -m unittest discover -s tests -v
```

- **C側の関数**: CPU使用率の計算、32bitカウンタの一周、アラートのヒステリシス、CSVのエスケープ、部分送信など
- **実際に動かすテスト**: `monitor.exe`をビルドして起動し、複数クライアントへの配信、切断、9人目の拒否、CSVへの記録、終了を確認
- **Python側の受信**: 途中で切れたデータ、壊れた行、履歴の上限、再接続
- **しきい値**: C側とPython側の値がそろっているか

ビルドと実行は一時フォルダの中で行うため、`build/`と`logs/`には影響しません。Dashboardの画面(Streamlit)は、テストの対象外です。

---

## 🔄 Data Flow

システム起動後は以下の流れでデータが処理されます。

**リアルタイム表示(TCP)**

```text
Windows API → C System Core → System Measurement → NDJSON
  → TCP Socket → Python LiveMonitor → Data Validation → In-memory History
  → Streamlit → Plotly → Dashboard
```

**ログ表示(CSV)**

```text
C System Core → CSV Logging (logs/*.csv) → Streamlit
  → Historical Logs / Process Ranking / Alert History
```

計測値はTCP送信の成否に関係なく、毎回CSVへ追記されます。Dashboardが接続していない間の履歴も残ります。

---

## 🧠 Design Considerations

### Why C?

OSレベルのシステム情報取得やWindows API、プロセス管理、ソケット通信を実際に理解することを目的としてC言語で監視コアを実装しています。

Pythonだけで完結させず、低レイヤー側をC、データ処理・可視化をPythonに分離することで、それぞれの言語の特性を活用しています。

### Why TCP?

CとPythonを同一プロセス内で動作させるのではなく、TCP通信によって分離することで、

```text
C System Core ↕ Network Interface ↕ Python Application
```

という疎結合な構成にしています。ライブ表示の部分は、将来的にC側とPython側を別PCで動作させることも可能な設計です(ただしプロセスランキング・過去ログ・アラート履歴はCSVを直接読み込むため、現状は同一マシン・同一フォルダ構成が前提です)。

### Why select() instead of threads?

計測ループの待ち時間を`select()`のタイムアウトとして使うことで、スレッドを増やさずに「一定間隔の計測」と「接続の受け付け・切断検知」を両立しています。共有データの排他制御が不要になり、構造をシンプルに保てます。

計測は前回の予定時刻を基準にした固定間隔で行うため、処理時間が積み重なって周期がずれていくことがありません。

### Why NDJSON?

リアルタイム監視ではデータが継続的に発生するため、1レコードを1行のJSONとして送信できるNDJSONを採用しています。ストリーム処理との相性が良く、受信側でも逐次処理できます。

---

## 🛡️ Error Handling

以下のようなケースを考慮しています。

- TCP接続失敗・TCP切断(`recv()`による即時検知)
- Dashboard再起動(計測は継続し、再接続で配信再開)
- 受信を止めたクライアント(送信タイムアウトで切断)
- 接続数の上限超過(新しい接続を拒否してログに記録)
- JSON Decode Error・不正なデータ(Python側)
- プロセスへのアクセス失敗(スキップして件数を表示)
- 計測値の読み取り失敗(その回をスキップしてログに記録)
- 環境変数の不正な値(既定値で起動してログに記録)
- TCP送信データの部分送信(`send_all()`)

## 🛡️ Security Notes

現状、TCP通信には認証・暗号化がありません。待ち受けアドレス(既定は`127.0.0.1`)に接続できる相手であれば誰でもデータを受信できる、ローカル環境での利用を前提とした設計です。`MONITOR_HOST`を`0.0.0.0`などにすると外部から接続できるようになるため、リモートPC監視(Future Improvementsに記載)に発展させる場合は、認証機構の追加が必須になります。

## ⚠️ Known Limitations

コードレビューを通じて、以下の点を認識しています。今後の改善候補です。

- **Python側の設定がハードコード**: C側はホスト・ポート・計測間隔を環境変数で変更できますが、Python側の接続先(`127.0.0.1:5000`)とライブ表示の更新間隔(10秒)はコードに直書きされています。また、WARNING / CRITICALのしきい値はC側とPython側の両方に定数として書かれていて、変えるときは両方を直す必要があります
- **プロセスランキング中は通信処理が止まる**: シングルスレッドのため、プロセス一覧の取得中(通常は一瞬)は接続の受け付けが少し遅れます。送信も同じスレッドで行うため、送信タイムアウト(3秒)に達するクライアントがいると、その分だけ計測が遅れます
- **アラートの状態は再起動で初期化**: `monitor.exe`を再起動するとレベルはNORMALから数え直すため、高負荷のまま再起動すると同じWARNINGがもう一度記録されます
- **ネットワーク量の二重計上の可能性**: 仮想スイッチ(Hyper-Vなど)を使っている環境では、物理アダプタと仮想アダプタの両方で同じ通信が数えられる場合があります
- **プロセス名の文字コード**: プロセス名はANSI版のAPI(`PROCESSENTRY32`)で取得しているため、日本語以外の非ASCII文字を含む名前は文字化けする場合があります
- **ディスクはCドライブのみ**: 監視対象のドライブは`C:\`に固定です
- **Python側のエラーログ**: Python側は`print`などでコンソールに出すだけのため、`logging`モジュールへの置き換えを検討しています

---

## 📈 Performance Considerations

システム監視処理による負荷を抑えるため、一定間隔で監視処理を実行しています。また、プロセスランキングについては毎回すべてのプロセス情報を取得するのではなく、一定間隔で実行する設計としています。

```text
通常監視        → 10秒間隔(固定周期。CPU計測のための待ち時間なし)
Process Ranking → 計測5回に1回(約50秒ごと)
```

計測間隔は環境変数`MONITOR_INTERVAL_MS`で、ランキングの頻度は`main.c`冒頭の`PROCESS_RANKING_INTERVAL`で変更できます。

---

## 🔮 Future Improvements

今後の拡張候補:

- [x] アラート自動生成(しきい値超え・回復をCSVに記録)
- [ ] しきい値の設定ファイル化(現状はC・Pythonの定数)
- [ ] プロセス終了・監視機能
- [ ] 設定ファイル対応(C側は環境変数で一部対応済み)
- [ ] Windows Service化
- [ ] リモートPC監視
- [x] 複数クライアント対応(`select()`で最大8クライアント)
- [ ] データベース保存
- [ ] Docker環境対応
- [ ] ユーザー認証(現状は認証なしのローカル通信が前提。詳細はSecurity Notes参照)
- [ ] Web API化
- [x] テストコード追加

---

## 🎯 Purpose

このプロジェクトでは、以下の技術を実践的に学習・実装することを目的としています。

**Low Level**: C言語、Windows API、プロセス管理、メモリ管理、ソケット通信、TCP/IP、I/O多重化(`select()`)

**Backend / Data**: Python、Socket、JSON / NDJSON、Pandas、CSV、Threading、データ処理

**Visualization**: Streamlit、Plotly、リアルタイムデータ可視化

単純なシステム情報表示ではなく、「OSレベルのデータ取得 → 通信 → データ処理 → 可視化」までを一つのシステムとして構築しています。

---

## 📘 読み解きワークシート(無料)

このリポジトリのコードを題材にした教材
**「AIが書いたコードを、自分のものにする 読み解きワークシート集 ― C System Monitor編」** を無料で公開しています。

👉 [ワークシートをダウンロード(PDF)](docs/yomitoki-c-system-monitor.pdf)

👉 [Zennで第1回を読む(Web版・無料)](https://zenn.dev/m4meshiba/books/33a1298524b52a)

### どんな教材?

AIに書いてもらったコードを「動いたからOK」で終わらせず、**自分で読んで、説明できるようになる**ための練習帳です。

- **練習問題集で「選べる」**: コードの意味を選択式で確認します
- **読み解きノートで「言える」**: 自分の言葉で説明を書いてみます

### こんな人におすすめ

- AIにコードを書いてもらっているけど、中身がよくわからない人
- C言語やWindows APIを、実際に動くツールで学びたい人
- TCP通信でC言語とPythonをつなぐ仕組みを知りたい人

### AIの利用について

このツールと教材は、AIを使いながら作成しています。AIを使えばここまで作れるということと同時に、AIがもっともらしいコードや文章を出してくるからこそ「自分で読み解く力」が大切だということを、この教材を通して伝えたいと考えています。

### シリーズについて

「AI読解力」を鍛えるシリーズとして、今後も続編を準備中です。

---

## 👨‍💻 Author

Portfolio Project — C System Monitor Ver.4

`C` / `Windows API` / `TCP` / `Python` / `Streamlit` / `Plotly`

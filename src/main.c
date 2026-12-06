/*
 * C System Monitor Ver.4
 *
 * Windows のシステムリソースを、決まった間隔で計測して、
 *   - logs/ の CSV に追記する
 *   - CPU / メモリ / ディスクが 70% / 90% を超えたら、アラートを記録する
 *   - つながっている全クライアントに、NDJSON(1行1JSON)で送る
 *
 * 計測は、クライアントがつながっていなくても、ずっと続ける。
 * 通信は、1つのスレッドの中で select() を使って見張るので、
 * 複数のクライアントがつなげて、切断にもすぐ気づける。
 *
 * ビルド(プロジェクトのフォルダで):
 *   gcc src/main.c -o build/monitor.exe -lpsapi -lws2_32 -liphlpapi
 *
 * 実行(プロジェクトのフォルダで):
 *   .\build\monitor.exe
 *
 * 環境変数(なくてもよい):
 *   MONITOR_HOST         待ち受けるアドレス  (既定 127.0.0.1)
 *   MONITOR_PORT         TCP のポート番号    (既定 5000)
 *   MONITOR_INTERVAL_MS  計測の間隔(ミリ秒) (既定 10000、最小 1000)
 */

/*
 * 古い MinGW と MinGW-w64 の、どちらのヘッダにもある API だけを使う。
 * そうすれば、どちらのコンパイラでも、同じコマンドでビルドできる。
 */
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <psapi.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Vista 以降の権限。古い MinGW のヘッダには、定義がないことがあるので、自分で定義する。 */
#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif


/* ---------- 設定 ---------- */

#define DEFAULT_HOST                "127.0.0.1"
#define DEFAULT_PORT                5000
#define DEFAULT_INTERVAL_MS         10000
#define MIN_INTERVAL_MS             1000
#define MAX_INTERVAL_MS             3600000

#define FIRST_MEASUREMENT_DELAY_MS  1000   /* CPU 使用率には、2回の計測が必要 */
#define PROCESS_RANKING_INTERVAL    5      /* 計測 N 回に 1 回 */
#define RANKING_TOP_N               10
#define MAX_PROCESSES               1024

#define MAX_INTERFACES              64

#define MAX_CLIENTS                 8
#define SEND_TIMEOUT_MS             3000   /* 受け取らない相手は、あきらめて切る */
#define MAX_WAIT_SLICE_MS           500    /* Ctrl+C に、すぐ気づくため */

#define LOG_DIR                     "logs"
#define SYSTEM_LOG_PATH             LOG_DIR "/system_monitor.csv"
#define RANKING_LOG_PATH            LOG_DIR "/process_ranking.csv"
#define ERROR_LOG_PATH              LOG_DIR "/error.log"
#define ALERT_LOG_PATH              LOG_DIR "/alert_log.csv"

/* dashboard.py の WARNING_THRESHOLD / CRITICAL_THRESHOLD と、同じ値にしておく。 */
#define ALERT_WARNING_THRESHOLD     70.0
#define ALERT_CRITICAL_THRESHOLD    90.0
#define ALERT_HYSTERESIS            5.0    /* ここまで下がったら、戻る */

#define SYSTEM_LOG_HEADER \
    "timestamp,cpu_usage,memory_usage,disk_usage,network_rx_kbps,network_tx_kbps"
#define RANKING_LOG_HEADER \
    "timestamp,rank,pid,process_name,memory_mb"
#define ALERT_LOG_HEADER \
    "timestamp,metric,level,previous_level,value"


/* ---------- 型 ---------- */

typedef struct
{
    char host[64];
    unsigned short port;
    DWORD interval_ms;
} Config;

/* ある瞬間の、生のカウンタ。使用率は、2回分の差から出す。 */
typedef struct
{
    ULONGLONG tick_ms;

    int has_cpu;
    ULONGLONG idle_time;
    ULONGLONG kernel_time;
    ULONGLONG user_time;

    int has_network;
    ULONGLONG rx_bytes;
    ULONGLONG tx_bytes;
} Sample;

typedef struct
{
    char timestamp[32];
    double cpu_usage;
    double memory_usage;
    double disk_usage;
    double network_rx_kbps;   /* 単位は KB/s(名前は、互換性のためそのまま) */
    double network_tx_kbps;
} Metrics;

typedef struct
{
    DWORD pid;
    char name[MAX_PATH];
    double memory_mb;
} ProcessInfo;

typedef enum
{
    LEVEL_NORMAL = 0,
    LEVEL_WARNING = 1,
    LEVEL_CRITICAL = 2
} AlertLevel;

/* 項目ごとの、今のアラートのレベル。計測と計測の間も、覚えておく。 */
typedef struct
{
    AlertLevel cpu;
    AlertLevel memory;
    AlertLevel disk;
} AlertState;


static volatile LONG g_running = 1;


/* ---------- 便利な関数 ---------- */

static void format_timestamp(char *buffer, size_t size)
{
    SYSTEMTIME st;

    GetLocalTime(&st);

    snprintf(
        buffer, size,
        "%04d-%02d-%02d %02d:%02d:%02d",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond
    );
}

/*
 * エラーを画面(stderr)に出し、logs/error.log にも追記する。
 * 画面だけだと消えてしまうので、あとから振り返れるようにする。
 */
static void log_error(const char *format, ...)
{
    char timestamp[32];
    char message[512];
    va_list args;

    format_timestamp(timestamp, sizeof(timestamp));

    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    fprintf(stderr, "[%s] ERROR: %s\n", timestamp, message);

    FILE *file = fopen(ERROR_LOG_PATH, "a");

    if (file != NULL)
    {
        fprintf(file, "[%s] %s\n", timestamp, message);
        fclose(file);
    }
}

static int ensure_log_directory(void)
{
    if (CreateDirectoryA(LOG_DIR, NULL) ||
        GetLastError() == ERROR_ALREADY_EXISTS)
    {
        return 1;
    }

    fprintf(stderr, "ERROR: Failed to create '%s' directory.\n", LOG_DIR);
    return 0;
}

static BOOL WINAPI console_ctrl_handler(DWORD control_type)
{
    switch (control_type)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
        InterlockedExchange(&g_running, 0);
        return TRUE;

    default:
        return FALSE;
    }
}

/* 文字列全体を、10進の数字として読む。min 以上 max 以下のときだけ 1 を返す。 */
static int parse_long(const char *text, long min, long max, long *out)
{
    char *end = NULL;
    long value = strtol(text, &end, 10);

    /* end は、数字として読めた部分の、次の位置。文字が残っていたら失敗。 */
    if (end == text || *end != '\0' || value < min || value > max)
    {
        return 0;
    }

    *out = value;
    return 1;
}

static void load_config(Config *config)
{
    const char *host = getenv("MONITOR_HOST");
    const char *port = getenv("MONITOR_PORT");
    const char *interval = getenv("MONITOR_INTERVAL_MS");
    long value;

    snprintf(
        config->host, sizeof(config->host), "%s",
        (host != NULL && host[0] != '\0') ? host : DEFAULT_HOST
    );

    config->port = DEFAULT_PORT;

    if (port != NULL && port[0] != '\0')
    {
        if (parse_long(port, 1, 65535, &value))
        {
            config->port = (unsigned short)value;
        }
        else
        {
            log_error("Invalid MONITOR_PORT '%s'. Using %d.", port, DEFAULT_PORT);
        }
    }

    config->interval_ms = DEFAULT_INTERVAL_MS;

    if (interval != NULL && interval[0] != '\0')
    {
        if (parse_long(interval, MIN_INTERVAL_MS, MAX_INTERVAL_MS, &value))
        {
            config->interval_ms = (DWORD)value;
        }
        else
        {
            log_error(
                "Invalid MONITOR_INTERVAL_MS '%s' (allowed %d-%d). Using %d.",
                interval, MIN_INTERVAL_MS, MAX_INTERVAL_MS, DEFAULT_INTERVAL_MS
            );
        }
    }
}


/* ---------- システムの計測 ---------- */

/*
 * 戻らない時計(時刻を直しても影響を受けない)の、ミリ秒。
 * GetTickCount64() は古い MinGW のヘッダにないことがあり、
 * GetTickCount() は 49.7 日で一周するので、QueryPerformanceCounter() を使う。
 */
static ULONGLONG monotonic_ms(void)
{
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;

    if (frequency.QuadPart == 0)
    {
        QueryPerformanceFrequency(&frequency);
    }

    QueryPerformanceCounter(&counter);

    return (ULONGLONG)(counter.QuadPart / (frequency.QuadPart / 1000));
}

static ULONGLONG filetime_to_u64(FILETIME ft)
{
    ULARGE_INTEGER value;

    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;

    return value.QuadPart;
}

/*
 * 2回の計測の間の、CPU 使用率。
 * 注意: GetSystemTimes() の kernel の時間には、idle の時間が、すでに含まれている。
 */
static double calculate_cpu_usage(const Sample *previous, const Sample *current)
{
    ULONGLONG idle = current->idle_time - previous->idle_time;
    ULONGLONG kernel = current->kernel_time - previous->kernel_time;
    ULONGLONG user = current->user_time - previous->user_time;
    ULONGLONG total = kernel + user;

    if (total == 0 || idle > total)
    {
        return 0.0;
    }

    return (double)(total - idle) / (double)total * 100.0;
}

/* 物理メモリの使用率(%)。失敗したら -1.0。 */
static double get_memory_usage(void)
{
    MEMORYSTATUSEX status;

    memset(&status, 0, sizeof(status));
    status.dwLength = sizeof(status);

    if (!GlobalMemoryStatusEx(&status) || status.ullTotalPhys == 0)
    {
        log_error("Failed to get memory information.");
        return -1.0;
    }

    return (double)(status.ullTotalPhys - status.ullAvailPhys)
         / (double)status.ullTotalPhys * 100.0;
}

/* C ドライブの使用率(%)。失敗したら -1.0。 */
static double get_disk_usage(void)
{
    ULARGE_INTEGER free_bytes_available;
    ULARGE_INTEGER total_bytes;
    ULARGE_INTEGER free_bytes;

    if (!GetDiskFreeSpaceExA("C:\\", &free_bytes_available,
                             &total_bytes, &free_bytes) ||
        total_bytes.QuadPart == 0)
    {
        log_error("Failed to get disk information.");
        return -1.0;
    }

    return (double)(total_bytes.QuadPart - free_bytes.QuadPart)
         / (double)total_bytes.QuadPart * 100.0;
}

/*
 * 動いているネットワークの口(ループバック以外)の、受信・送信バイト数の合計を、
 * 64 ビットの「積み上げた合計」として返す。
 *
 * GetIfTable() のカウンタは 32 ビットで、4GB で 0 に戻る(一周する)。
 * そのまま使うとグラフが飛ぶので、口ごとに前回の値を覚えておき、
 * 差分だけを 64 ビットの合計に足す。DWORD どうしの引き算なら、
 * 一周しても正しい差分になる(1回の間に 4GB 以上通信しない限り)。
 * 初めて見た口は、前回の値がないので、0 として扱う。
 */
typedef struct
{
    DWORD index;
    DWORD in_octets;
    DWORD out_octets;
} InterfaceCounter;

static int get_network_bytes(ULONGLONG *rx_bytes, ULONGLONG *tx_bytes)
{
    /* static: 関数が終わっても、前回の値を覚えておく。 */
    static InterfaceCounter previous[MAX_INTERFACES];
    static int previous_count = 0;
    static ULONGLONG total_rx = 0;
    static ULONGLONG total_tx = 0;

    InterfaceCounter current[MAX_INTERFACES];
    int current_count = 0;
    DWORD buffer_size = 0;

    DWORD result = GetIfTable(NULL, &buffer_size, FALSE);

    if (result != ERROR_INSUFFICIENT_BUFFER && result != NO_ERROR)
    {
        log_error("Failed to get network interface table size.");
        return 0;
    }

    PMIB_IFTABLE table = (PMIB_IFTABLE)malloc(buffer_size);

    if (table == NULL)
    {
        log_error("Out of memory while reading network interfaces.");
        return 0;
    }

    if (GetIfTable(table, &buffer_size, FALSE) != NO_ERROR)
    {
        log_error("Failed to get network interface table.");
        free(table);
        return 0;
    }

    for (DWORD i = 0; i < table->dwNumEntries; i++)
    {
        const MIB_IFROW *row = &table->table[i];

        /* ループバック(自分自身との通信)と、止まっている口は、数えない。 */
        if (row->dwType == MIB_IF_TYPE_LOOPBACK ||
            row->dwOperStatus != MIB_IF_OPER_STATUS_OPERATIONAL)
        {
            continue;
        }

        if (current_count >= MAX_INTERFACES)
        {
            break;
        }

        InterfaceCounter *now = &current[current_count++];
        now->index = row->dwIndex;
        now->in_octets = row->dwInOctets;
        now->out_octets = row->dwOutOctets;

        /* 前回も見た口だけ、差分を足す。DWORD どうしの引き算なので、一周しても正しい。 */
        for (int j = 0; j < previous_count; j++)
        {
            if (previous[j].index == now->index)
            {
                total_rx += (DWORD)(now->in_octets - previous[j].in_octets);
                total_tx += (DWORD)(now->out_octets - previous[j].out_octets);
                break;
            }
        }
    }

    free(table);

    /* 止まった口は、ここで忘れる。戻ってきたら、初めて見た口として扱う。 */
    memcpy(previous, current, sizeof(InterfaceCounter) * (size_t)current_count);
    previous_count = current_count;

    *rx_bytes = total_rx;
    *tx_bytes = total_tx;

    return 1;
}

static void take_sample(Sample *sample)
{
    FILETIME idle;
    FILETIME kernel;
    FILETIME user;

    memset(sample, 0, sizeof(*sample));

    sample->tick_ms = monotonic_ms();

    if (GetSystemTimes(&idle, &kernel, &user))
    {
        sample->has_cpu = 1;
        sample->idle_time = filetime_to_u64(idle);
        sample->kernel_time = filetime_to_u64(kernel);
        sample->user_time = filetime_to_u64(user);
    }
    else
    {
        log_error("Failed to get system times.");
    }

    sample->has_network =
        get_network_bytes(&sample->rx_bytes, &sample->tx_bytes);
}

static double bytes_to_kbps(ULONGLONG previous, ULONGLONG current,
                            double elapsed_sec)
{
    if (current < previous || elapsed_sec <= 0.0)
    {
        return 0.0;
    }

    return (double)(current - previous) / 1024.0 / elapsed_sec;
}

/*
 * 新しく計測して、前回の計測との差から、使用率などを出す。
 * 成功しても失敗しても、前回の計測は、今回のものに入れ替える。
 */
static int collect_metrics(Sample *previous, Metrics *metrics)
{
    Sample current;
    int ok = 1;

    take_sample(&current);

    memset(metrics, 0, sizeof(*metrics));
    format_timestamp(metrics->timestamp, sizeof(metrics->timestamp));

    double elapsed_sec =
        (double)(current.tick_ms - previous->tick_ms) / 1000.0;

    if (previous->has_cpu && current.has_cpu)
    {
        metrics->cpu_usage = calculate_cpu_usage(previous, &current);
    }

    if (previous->has_network && current.has_network)
    {
        metrics->network_rx_kbps =
            bytes_to_kbps(previous->rx_bytes, current.rx_bytes, elapsed_sec);
        metrics->network_tx_kbps =
            bytes_to_kbps(previous->tx_bytes, current.tx_bytes, elapsed_sec);
    }

    metrics->memory_usage = get_memory_usage();
    metrics->disk_usage = get_disk_usage();

    if (metrics->memory_usage < 0.0 || metrics->disk_usage < 0.0)
    {
        ok = 0;
    }

    *previous = current;

    return ok;
}


/* ---------- CSV ---------- */

/* CSV を追記で開く。新しいファイル(中身が空)なら、先にヘッダを書く。 */
static FILE *open_csv(const char *path, const char *header)
{
    FILE *file = fopen(path, "a");

    if (file == NULL)
    {
        log_error("Failed to open %s.", path);
        return NULL;
    }

    fseek(file, 0, SEEK_END);

    if (ftell(file) == 0)
    {
        fprintf(file, "%s\n", header);
    }

    return file;
}

/*
 * CSV の 1 マスを書く(RFC 4180 という決まりに従う)。
 * , " 改行 のどれかを含むときは、全体を " で囲み、中の " は 2 つ重ねる。
 */
static void write_csv_field(FILE *file, const char *value)
{
    /* 特別な文字がなければ、囲まずに、そのまま書く。 */
    if (strpbrk(value, ",\"\r\n") == NULL)
    {
        fputs(value, file);
        return;
    }

    fputc('"', file);

    for (const char *p = value; *p != '\0'; p++)
    {
        /* " は、2 つ重ねて書く(CSV の決まり)。 */
        if (*p == '"')
        {
            fputc('"', file);
        }

        fputc(*p, file);
    }

    fputc('"', file);
}

static void log_system_metrics(const Metrics *m)
{
    FILE *file = open_csv(SYSTEM_LOG_PATH, SYSTEM_LOG_HEADER);

    if (file == NULL)
    {
        return;
    }

    fprintf(
        file,
        "%s,%.2f,%.2f,%.2f,%.2f,%.2f\n",
        m->timestamp,
        m->cpu_usage,
        m->memory_usage,
        m->disk_usage,
        m->network_rx_kbps,
        m->network_tx_kbps
    );

    fclose(file);
}


/* ---------- アラート ---------- */

static const char *level_name(AlertLevel level)
{
    switch (level)
    {
    case LEVEL_CRITICAL: return "CRITICAL";
    case LEVEL_WARNING:  return "WARNING";
    default:             return "NORMAL";
    }
}

/*
 * 1 つの項目の、新しいアラートのレベルを決める。
 *
 * 上がるときは、すぐ上げる。戻るときは、今のレベルのしきい値より
 * ALERT_HYSTERESIS だけ下がるまで待つ。そうすれば、70% のあたりを
 * 行ったり来たりしても、計測のたびにアラートが出ない。
 */
static AlertLevel evaluate_level(double value, AlertLevel current)
{
    /* まず、しきい値だけでレベルを決める(raw)。 */
    AlertLevel raw = LEVEL_NORMAL;

    if (value >= ALERT_CRITICAL_THRESHOLD)
    {
        raw = LEVEL_CRITICAL;
    }
    else if (value >= ALERT_WARNING_THRESHOLD)
    {
        raw = LEVEL_WARNING;
    }

    /* 上がるとき(と、変わらないとき)は、そのまま返す。 */
    if (raw >= current)
    {
        return raw;
    }

    /* 戻るとき: しきい値より ALERT_HYSTERESIS 下がるまでは、今のレベルのまま。 */
    double threshold = (current == LEVEL_CRITICAL)
                     ? ALERT_CRITICAL_THRESHOLD
                     : ALERT_WARNING_THRESHOLD;

    if (value >= threshold - ALERT_HYSTERESIS)
    {
        return current;
    }

    return raw;
}

/* レベルが変わったときだけ、アラートを記録する(戻ったときも記録する)。 */
static void check_metric_alert(const char *timestamp, const char *metric,
                               double value, AlertLevel *level)
{
    AlertLevel next = evaluate_level(value, *level);

    /* 変わっていなければ、何もしない(同じ行を、何度も書かない)。 */
    if (next == *level)
    {
        return;
    }

    printf("ALERT      : %s %s -> %s (%.2f %%)\n",
           metric, level_name(*level), level_name(next), value);

    FILE *file = open_csv(ALERT_LOG_PATH, ALERT_LOG_HEADER);

    if (file != NULL)
    {
        fprintf(file, "%s,%s,%s,%s,%.2f\n",
                timestamp, metric, level_name(next), level_name(*level), value);
        fclose(file);
    }

    *level = next;
}

static void check_alerts(const Metrics *m, AlertState *state)
{
    check_metric_alert(m->timestamp, "CPU", m->cpu_usage, &state->cpu);
    check_metric_alert(m->timestamp, "Memory", m->memory_usage, &state->memory);
    check_metric_alert(m->timestamp, "Disk", m->disk_usage, &state->disk);
}


/* ---------- プロセスのランキング ---------- */

static int compare_memory_desc(const void *a, const void *b)
{
    const ProcessInfo *pa = (const ProcessInfo *)a;
    const ProcessInfo *pb = (const ProcessInfo *)b;

    if (pa->memory_mb < pb->memory_mb) return 1;
    if (pa->memory_mb > pb->memory_mb) return -1;
    return 0;
}

/*
 * GetProcessMemoryInfo() に必要な、いちばん弱い権限で、プロセスを開く。
 * PROCESS_QUERY_LIMITED_INFORMATION の方が、開けるプロセスが多いので、
 * スキップされるプロセスが減る。
 */
static HANDLE open_process_for_memory_info(DWORD pid)
{
    HANDLE handle = OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);

    if (handle == NULL)
    {
        handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    }

    return handle;
}

/*
 * プロセスを集めて、ワーキングセット(使っているメモリ)の大きい順に並べ、
 * 上位 N 件を画面に出して、CSV に追記する。
 */
static void update_process_ranking(const char *timestamp)
{
    /* static: 約 280KB あり、スタックに置くには大きすぎる */
    static ProcessInfo processes[MAX_PROCESSES];

    PROCESSENTRY32 entry;
    int count = 0;
    int skipped = 0;
    int truncated = 0;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);

    if (snapshot == INVALID_HANDLE_VALUE)
    {
        log_error("Failed to create process snapshot.");
        return;
    }

    memset(&entry, 0, sizeof(entry));
    entry.dwSize = sizeof(entry);

    if (!Process32First(snapshot, &entry))
    {
        log_error("Failed to get first process information.");
        CloseHandle(snapshot);
        return;
    }

    do
    {
        if (entry.th32ProcessID == 0)
        {
            continue;   /* System Idle Process(本物のプロセスではない) */
        }

        if (count >= MAX_PROCESSES)
        {
            truncated = 1;
            break;
        }

        HANDLE process = open_process_for_memory_info(entry.th32ProcessID);

        if (process == NULL)
        {
            skipped++;
            continue;
        }

        PROCESS_MEMORY_COUNTERS counters;

        if (GetProcessMemoryInfo(process, &counters, sizeof(counters)))
        {
            processes[count].pid = entry.th32ProcessID;
            snprintf(processes[count].name, sizeof(processes[count].name),
                     "%s", entry.szExeFile);
            processes[count].memory_mb =
                (double)counters.WorkingSetSize / (1024.0 * 1024.0);
            count++;
        }
        else
        {
            skipped++;
        }

        CloseHandle(process);
    }
    while (Process32Next(snapshot, &entry));

    CloseHandle(snapshot);

    if (truncated)
    {
        log_error("Process count exceeded %d. Remaining processes ignored.",
                  MAX_PROCESSES);
    }

    qsort(processes, (size_t)count, sizeof(ProcessInfo), compare_memory_desc);

    int limit = count < RANKING_TOP_N ? count : RANKING_TOP_N;

    printf("\nProcess Memory Ranking\n");
    printf("------------------------------------------------------------\n");
    printf("%-6s %-8s %-30s %12s\n", "Rank", "PID", "Process Name", "Memory");
    printf("------------------------------------------------------------\n");

    for (int i = 0; i < limit; i++)
    {
        printf("%-6d %-8lu %-30s %9.2f MB\n",
               i + 1, processes[i].pid, processes[i].name,
               processes[i].memory_mb);
    }

    FILE *file = open_csv(RANKING_LOG_PATH, RANKING_LOG_HEADER);

    if (file == NULL)
    {
        return;
    }

    for (int i = 0; i < limit; i++)
    {
        fprintf(file, "%s,%d,%lu,", timestamp, i + 1, processes[i].pid);
        write_csv_field(file, processes[i].name);
        fprintf(file, ",%.2f\n", processes[i].memory_mb);
    }

    fclose(file);

    printf("Process ranking logged. Collected: %d, Skipped: %d\n",
           count, skipped);
}


/* ---------- TCP ---------- */

/* send() が一部しか送らなくても、データを最後まで送り切る。 */
static int send_all(SOCKET socket, const char *data, int length)
{
    int total_sent = 0;

    /* send() は、渡した量より少なく送ることがある。だから、残りがなくなるまで繰り返す。 */
    while (total_sent < length)
    {
        int sent = send(socket, data + total_sent, length - total_sent, 0);

        /* 失敗(SOCKET_ERROR)と、もう送れない(0)は、続けても意味がないので、あきらめる。 */
        if (sent == SOCKET_ERROR || sent == 0)
        {
            return 0;
        }

        total_sent += sent;
    }

    return 1;
}

static SOCKET create_server_socket(const Config *config)
{
    struct sockaddr_in address;
    SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (server == INVALID_SOCKET)
    {
        log_error("Failed to create socket. Error: %d", WSAGetLastError());
        return INVALID_SOCKET;
    }

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(config->port);
    address.sin_addr.s_addr = inet_addr(config->host);

    if (address.sin_addr.s_addr == INADDR_NONE)
    {
        log_error("Invalid host address '%s'.", config->host);
        closesocket(server);
        return INVALID_SOCKET;
    }

    if (bind(server, (struct sockaddr *)&address, sizeof(address)) == SOCKET_ERROR)
    {
        log_error("Failed to bind %s:%u. Error: %d (port already in use?)",
                  config->host, config->port, WSAGetLastError());
        closesocket(server);
        return INVALID_SOCKET;
    }

    if (listen(server, SOMAXCONN) == SOCKET_ERROR)
    {
        log_error("Failed to listen on socket. Error: %d", WSAGetLastError());
        closesocket(server);
        return INVALID_SOCKET;
    }

    return server;
}

static int count_clients(const SOCKET clients[])
{
    int count = 0;

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] != INVALID_SOCKET)
        {
            count++;
        }
    }

    return count;
}

static void close_client(SOCKET clients[], int index, const char *reason)
{
    closesocket(clients[index]);
    clients[index] = INVALID_SOCKET;

    printf("Client #%d disconnected (%s). Active clients: %d\n",
           index, reason, count_clients(clients));
}

/*
 * 新しいクライアントを受け付ける。直近の計測値があれば、すぐに送る。
 * そうすれば、Dashboard は、次の計測まで待たずに表示できる。
 */
static void accept_client(SOCKET server, SOCKET clients[], const char *latest)
{
    struct sockaddr_in address;
    int address_size = sizeof(address);
    int slot = -1;

    SOCKET client = accept(server, (struct sockaddr *)&address, &address_size);

    if (client == INVALID_SOCKET)
    {
        log_error("Failed to accept client. Error: %d", WSAGetLastError());
        return;
    }

    /* いちばん小さい番号の、空きマスを探す。 */
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] == INVALID_SOCKET)
        {
            slot = i;
            break;
        }
    }

    if (slot < 0)
    {
        log_error("Too many clients (max %d). Connection rejected.", MAX_CLIENTS);
        closesocket(client);
        return;
    }

    /* 受け取らなくなった相手のせいで、計測のループを止めてはいけない。 */
    DWORD timeout = SEND_TIMEOUT_MS;
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
               (const char *)&timeout, sizeof(timeout));

    clients[slot] = client;

    printf("Client #%d connected from %s:%u. Active clients: %d\n",
           slot, inet_ntoa(address.sin_addr), ntohs(address.sin_port),
           count_clients(clients));

    if (latest[0] != '\0' &&
        !send_all(client, latest, (int)strlen(latest)))
    {
        close_client(clients, slot, "send failed");
    }
}

static void broadcast(SOCKET clients[], const char *message)
{
    int length = (int)strlen(message);

    /* 送れなかったクライアントだけ閉じて、ほかへの送信は続ける。 */
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] != INVALID_SOCKET &&
            !send_all(clients[i], message, length))
        {
            close_client(clients, i, "send failed");
        }
    }
}

/*
 * 最大 timeout_ms のあいだ、通信の出来事を待つ。
 *   - サーバーの SOCKET に来た、新しい接続
 *   - クライアントの SOCKET の、切断(recv() が 0 を返す)
 */
static void wait_for_network_events(SOCKET server, SOCKET clients[],
                                    DWORD timeout_ms, const char *latest)
{
    fd_set read_set;
    struct timeval timeout;

    /* サーバー(新しい接続)と、つながっている全クライアントを、見張る対象にする。 */
    FD_ZERO(&read_set);
    FD_SET(server, &read_set);

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] != INVALID_SOCKET)
        {
            FD_SET(clients[i], &read_set);
        }
    }

    timeout.tv_sec = (long)(timeout_ms / 1000);
    timeout.tv_usec = (long)(timeout_ms % 1000) * 1000;

    /* select() は、read_set を「読めるものだけが残った集まり」に書き換えて返す。 */
    int ready = select(0, &read_set, NULL, NULL, &timeout);

    if (ready == SOCKET_ERROR)
    {
        log_error("select() failed. Error: %d", WSAGetLastError());
        Sleep(timeout_ms);
        return;
    }

    if (ready == 0)
    {
        return;   /* 時間切れ: 何も起きなかった */
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] == INVALID_SOCKET || !FD_ISSET(clients[i], &read_set))
        {
            continue;
        }

        char buffer[256];
        int received = recv(clients[i], buffer, sizeof(buffer), 0);

        if (received == 0)
        {
            close_client(clients, i, "closed by peer");
        }
        else if (received == SOCKET_ERROR)
        {
            close_client(clients, i, "receive error");
        }
        /* クライアントから届いたデータは、使わずに捨てる。 */
    }

    if (FD_ISSET(server, &read_set))
    {
        accept_client(server, clients, latest);
    }
}


/* ---------- 計測 1 回分 ---------- */

static void format_json(const Metrics *m, char *buffer, size_t size)
{
    snprintf(
        buffer, size,
        "{\"timestamp\":\"%s\","
        "\"cpu\":%.2f,"
        "\"memory\":%.2f,"
        "\"disk\":%.2f,"
        "\"network_rx_kbps\":%.2f,"
        "\"network_tx_kbps\":%.2f}\n",
        m->timestamp,
        m->cpu_usage,
        m->memory_usage,
        m->disk_usage,
        m->network_rx_kbps,
        m->network_tx_kbps
    );
}

static void print_metrics(const Metrics *m, int active_clients)
{
    printf("Time       : %s\n", m->timestamp);
    printf("CPU        : %.2f %%\n", m->cpu_usage);
    printf("Memory     : %.2f %%\n", m->memory_usage);
    printf("Disk       : %.2f %%\n", m->disk_usage);
    printf("Network RX : %.2f KB/s\n", m->network_rx_kbps);
    printf("Network TX : %.2f KB/s\n", m->network_tx_kbps);
    printf("Clients    : %d\n", active_clients);
}

static void run_measurement(int measurement_count, Sample *previous,
                            AlertState *alerts, SOCKET clients[],
                            char *latest, size_t latest_size)
{
    Metrics metrics;

    printf("\n========== Measurement %d ==========\n", measurement_count);

    if (!collect_metrics(previous, &metrics))
    {
        log_error("Measurement %d skipped because of a read failure.",
                  measurement_count);
        return;
    }

    format_json(&metrics, latest, latest_size);

    print_metrics(&metrics, count_clients(clients));

    /* CSV には、クライアントがいてもいなくても、毎回書く。 */
    log_system_metrics(&metrics);

    check_alerts(&metrics, alerts);

    broadcast(clients, latest);

    if (measurement_count % PROCESS_RANKING_INTERVAL == 0)
    {
        update_process_ranking(metrics.timestamp);
    }
}


/* ---------- main ---------- */

int main(void)
{
    Config config;
    WSADATA wsa_data;
    SOCKET server;
    SOCKET clients[MAX_CLIENTS];
    SYSTEM_INFO system_info;
    Sample previous;
    AlertState alerts = { LEVEL_NORMAL, LEVEL_NORMAL, LEVEL_NORMAL };
    char latest[512] = "";
    int measurement_count = 0;

    if (!ensure_log_directory())
    {
        return 1;
    }

    load_config(&config);

    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        log_error("Failed to initialize Winsock.");
        return 1;
    }

    server = create_server_socket(&config);

    if (server == INVALID_SOCKET)
    {
        WSACleanup();
        return 1;
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        clients[i] = INVALID_SOCKET;
    }

    GetSystemInfo(&system_info);

    printf("========================================\n");
    printf("       C SYSTEM MONITOR Ver.4\n");
    printf("========================================\n\n");
    printf("TCP Server : %s:%u (max %d clients)\n",
           config.host, config.port, MAX_CLIENTS);
    printf("Interval   : %lu ms\n", config.interval_ms);
    printf("CPU Cores  : %lu\n", system_info.dwNumberOfProcessors);
    printf("Logs       : %s/\n", LOG_DIR);
    printf("\nMonitoring started. Press Ctrl+C to stop.\n");

    /* 基準になる最初の計測。1 回目の計測は、これと比べる。 */
    take_sample(&previous);

    ULONGLONG next_measurement = previous.tick_ms + FIRST_MEASUREMENT_DELAY_MS;

    while (g_running)
    {
        ULONGLONG now = monotonic_ms();

        if (now >= next_measurement)
        {
            measurement_count++;

            run_measurement(measurement_count, &previous, &alerts,
                            clients, latest, sizeof(latest));

            /* 予定の時刻を基準に、次の時刻を決める。遅れたら、間に合わなかった分はとばす。 */
            next_measurement += config.interval_ms;
            now = monotonic_ms();

            if (next_measurement <= now)
            {
                next_measurement = now + config.interval_ms;
            }

            continue;
        }

        /* 次の計測まで、最大 MAX_WAIT_SLICE_MS ずつ待つ(Ctrl+C にすぐ気づくため)。 */
        ULONGLONG remaining = next_measurement - now;
        DWORD wait_ms = remaining > MAX_WAIT_SLICE_MS
                      ? MAX_WAIT_SLICE_MS
                      : (DWORD)remaining;

        wait_for_network_events(server, clients, wait_ms, latest);
    }

    printf("\nShutting down...\n");

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] != INVALID_SOCKET)
        {
            closesocket(clients[i]);
        }
    }

    closesocket(server);
    WSACleanup();

    printf("Stopped. Total measurements: %d\n", measurement_count);

    return 0;
}

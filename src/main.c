/*
 * C System Monitor Ver.4
 *
 * Measures Windows system resources at a fixed interval and
 *   - appends them to CSV files under logs/
 *   - records an alert when CPU / Memory / Disk crosses 70% / 90%
 *   - streams them as NDJSON to every connected TCP client
 *
 * Measurement runs continuously, whether or not a client is connected.
 * Networking is handled in a single thread with select(), so several
 * clients can connect, and disconnects are noticed immediately.
 *
 * Build (from project root):
 *   gcc src/main.c -o build/monitor.exe -lpsapi -lws2_32 -liphlpapi
 *
 * Run (from project root):
 *   .\build\monitor.exe
 *
 * Optional environment variables:
 *   MONITOR_HOST         bind address        (default 127.0.0.1)
 *   MONITOR_PORT         TCP port            (default 5000)
 *   MONITOR_INTERVAL_MS  measurement period  (default 10000, min 1000)
 */

/*
 * Only APIs declared by both old MinGW and MinGW-w64 headers are used,
 * so the same build command works on either toolchain.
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

/* Vista+ access right; some older MinGW headers do not define it. */
#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif


/* ---------- Settings ---------- */

#define DEFAULT_HOST                "127.0.0.1"
#define DEFAULT_PORT                5000
#define DEFAULT_INTERVAL_MS         10000
#define MIN_INTERVAL_MS             1000
#define MAX_INTERVAL_MS             3600000

#define FIRST_MEASUREMENT_DELAY_MS  1000   /* CPU usage needs two samples */
#define PROCESS_RANKING_INTERVAL    5      /* every N measurements */
#define RANKING_TOP_N               10
#define MAX_PROCESSES               1024

#define MAX_INTERFACES              64

#define MAX_CLIENTS                 8
#define SEND_TIMEOUT_MS             3000   /* a stalled client is dropped */
#define MAX_WAIT_SLICE_MS           500    /* keeps Ctrl+C responsive */

#define LOG_DIR                     "logs"
#define SYSTEM_LOG_PATH             LOG_DIR "/system_monitor.csv"
#define RANKING_LOG_PATH            LOG_DIR "/process_ranking.csv"
#define ERROR_LOG_PATH              LOG_DIR "/error.log"
#define ALERT_LOG_PATH              LOG_DIR "/alert_log.csv"

/* Keep these in sync with WARNING_THRESHOLD / CRITICAL_THRESHOLD in dashboard.py. */
#define ALERT_WARNING_THRESHOLD     70.0
#define ALERT_CRITICAL_THRESHOLD    90.0
#define ALERT_HYSTERESIS            5.0    /* recover only when this far below */

#define SYSTEM_LOG_HEADER \
    "timestamp,cpu_usage,memory_usage,disk_usage,network_rx_kbps,network_tx_kbps"
#define RANKING_LOG_HEADER \
    "timestamp,rank,pid,process_name,memory_mb"
#define ALERT_LOG_HEADER \
    "timestamp,metric,level,previous_level,value"


/* ---------- Types ---------- */

typedef struct
{
    char host[64];
    unsigned short port;
    DWORD interval_ms;
} Config;

/* Raw counters taken at one moment. Usage values are derived from two samples. */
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
    double network_rx_kbps;   /* unit: KB/s (name kept for compatibility) */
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

/* Current alert level of each metric, kept between measurements. */
typedef struct
{
    AlertLevel cpu;
    AlertLevel memory;
    AlertLevel disk;
} AlertState;


static volatile LONG g_running = 1;


/* ---------- Utilities ---------- */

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
 * Print an error to stderr and append it to logs/error.log
 * so that problems can be reviewed later.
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

/* Parse a whole decimal string. Returns 1 only if it is in [min, max]. */
static int parse_long(const char *text, long min, long max, long *out)
{
    char *end = NULL;
    long value = strtol(text, &end, 10);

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


/* ---------- System metrics ---------- */

/*
 * Milliseconds from a monotonic clock (not affected by clock changes).
 * QueryPerformanceCounter() is used because GetTickCount64() is missing
 * from some older MinGW headers, and GetTickCount() wraps after 49.7 days.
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
 * CPU usage between two samples.
 * Note: kernel time returned by GetSystemTimes() already includes idle time.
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

/* Physical memory usage in percent, or -1.0 on failure. */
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

/* C: drive usage in percent, or -1.0 on failure. */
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
 * Total RX/TX bytes of operational, non-loopback interfaces,
 * returned as 64-bit running totals.
 *
 * GetIfTable() counters are 32-bit and wrap around at 4 GB. To avoid a
 * jump in the graph, the previous counter of each interface is kept and
 * only the difference is added to a 64-bit total. Unsigned DWORD
 * subtraction gives the correct difference even across one wrap
 * (fine unless an interface moves more than 4 GB in one interval).
 * An interface seen for the first time contributes 0.
 */
typedef struct
{
    DWORD index;
    DWORD in_octets;
    DWORD out_octets;
} InterfaceCounter;

static int get_network_bytes(ULONGLONG *rx_bytes, ULONGLONG *tx_bytes)
{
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

    /* Interfaces that went down are dropped; if they come back they start fresh. */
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
 * Take a new sample and compute metrics against the previous one.
 * The previous sample is replaced either way.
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

/* Open a CSV for appending and write the header if the file is new. */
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
 * Write one CSV field (RFC 4180).
 * Values containing , " CR or LF are quoted, and " is doubled.
 */
static void write_csv_field(FILE *file, const char *value)
{
    if (strpbrk(value, ",\"\r\n") == NULL)
    {
        fputs(value, file);
        return;
    }

    fputc('"', file);

    for (const char *p = value; *p != '\0'; p++)
    {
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


/* ---------- Alerts ---------- */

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
 * Decide the new alert level of one metric.
 *
 * Going up happens immediately. Going down needs the value to drop
 * ALERT_HYSTERESIS points below the current level's threshold, so a value
 * hovering around 70% does not produce an alert every measurement.
 */
static AlertLevel evaluate_level(double value, AlertLevel current)
{
    AlertLevel raw = LEVEL_NORMAL;

    if (value >= ALERT_CRITICAL_THRESHOLD)
    {
        raw = LEVEL_CRITICAL;
    }
    else if (value >= ALERT_WARNING_THRESHOLD)
    {
        raw = LEVEL_WARNING;
    }

    if (raw >= current)
    {
        return raw;
    }

    double threshold = (current == LEVEL_CRITICAL)
                     ? ALERT_CRITICAL_THRESHOLD
                     : ALERT_WARNING_THRESHOLD;

    if (value >= threshold - ALERT_HYSTERESIS)
    {
        return current;
    }

    return raw;
}

/* Record an alert only when the level changes (including recovery). */
static void check_metric_alert(const char *timestamp, const char *metric,
                               double value, AlertLevel *level)
{
    AlertLevel next = evaluate_level(value, *level);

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


/* ---------- Process ranking ---------- */

static int compare_memory_desc(const void *a, const void *b)
{
    const ProcessInfo *pa = (const ProcessInfo *)a;
    const ProcessInfo *pb = (const ProcessInfo *)b;

    if (pa->memory_mb < pb->memory_mb) return 1;
    if (pa->memory_mb > pb->memory_mb) return -1;
    return 0;
}

/*
 * Open a process with the minimum rights needed for GetProcessMemoryInfo().
 * PROCESS_QUERY_LIMITED_INFORMATION is allowed for more processes than
 * PROCESS_QUERY_INFORMATION, so fewer processes are skipped.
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
 * Collect processes, sort by working set size,
 * print the top N, and append them to CSV.
 */
static void update_process_ranking(const char *timestamp)
{
    /* static: about 280 KB, too large to keep on the stack */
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
            continue;   /* System Idle Process */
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

/* Send the whole buffer even when send() transmits only part of it. */
static int send_all(SOCKET socket, const char *data, int length)
{
    int total_sent = 0;

    while (total_sent < length)
    {
        int sent = send(socket, data + total_sent, length - total_sent, 0);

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
 * Accept a new client. The latest measurement (if any) is sent
 * right away so the dashboard does not wait for the next cycle.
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

    /* A client that stops reading must not block the measurement loop. */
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
 * Wait up to timeout_ms for network events:
 *   - new connections on the server socket
 *   - disconnects (recv() returns 0) on client sockets
 */
static void wait_for_network_events(SOCKET server, SOCKET clients[],
                                    DWORD timeout_ms, const char *latest)
{
    fd_set read_set;
    struct timeval timeout;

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

    int ready = select(0, &read_set, NULL, NULL, &timeout);

    if (ready == SOCKET_ERROR)
    {
        log_error("select() failed. Error: %d", WSAGetLastError());
        Sleep(timeout_ms);
        return;
    }

    if (ready == 0)
    {
        return;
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
        /* Data sent by clients is not used; it is simply discarded. */
    }

    if (FD_ISSET(server, &read_set))
    {
        accept_client(server, clients, latest);
    }
}


/* ---------- Measurement cycle ---------- */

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

    /* CSV is written every time, regardless of client connections. */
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

    /* Baseline sample: the first measurement compares against it. */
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

            /* Fixed-rate schedule; if we fell behind, skip missed slots. */
            next_measurement += config.interval_ms;
            now = monotonic_ms();

            if (next_measurement <= now)
            {
                next_measurement = now + config.interval_ms;
            }

            continue;
        }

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

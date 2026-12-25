/*
 * main.c の計算・判定・CSV・送信のテスト。
 *
 * main.c は変更せずに、丸ごと取り込んで、中の static 関数を直接呼ぶ。
 * main() は名前を変えて、動かないようにする。
 * GetIfTable() と send() は偽物に差し替えて、めったに起きない場面を作る。
 *
 * tests/test_monitor.py が、ビルドして、一時フォルダの中で実行する。
 */
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static DWORD WINAPI fake_get_if_table(PMIB_IFTABLE table, PULONG size, BOOL order);
static int WSAAPI fake_send(SOCKET socket, const char *data, int length, int flags);

#define main       monitor_main
#define GetIfTable fake_get_if_table
#define send       fake_send
#include "../src/main.c"
#undef main
#undef GetIfTable
#undef send


/* ---------- 小さなテストの道具 ---------- */

static int g_checks = 0;
static int g_failures = 0;

static void check(int ok, const char *text, int line)
{
    g_checks++;

    if (!ok)
    {
        g_failures++;
        printf("FAIL line %d: %s\n", line, text);
    }
}

#define CHECK(condition)        check((condition) != 0, #condition, __LINE__)
#define CHECK_NEAR(actual, expected) \
    check(fabs((actual) - (expected)) < 0.0001, #actual " == " #expected, __LINE__)

static void check_file(const char *path, const char *expected, int line)
{
    char content[2048];
    size_t length = 0;
    FILE *file = fopen(path, "r");

    if (file != NULL)
    {
        length = fread(content, 1, sizeof(content) - 1, file);
        fclose(file);
    }

    content[length] = '\0';

    if (strcmp(content, expected) != 0)
    {
        printf("--- %s ---\n%s--- expected ---\n%s", path, content, expected);
    }

    check(strcmp(content, expected) == 0, path, line);
}

#define CHECK_FILE(path, expected) check_file((path), (expected), __LINE__)


/* ---------- 設定 ---------- */

static void test_parse_long(void)
{
    long value = -1;

    CHECK(parse_long("1", 1, 65535, &value) && value == 1);
    CHECK(parse_long("65535", 1, 65535, &value) && value == 65535);

    /* 失敗したときは、value を書き換えない。 */
    CHECK(!parse_long("0", 1, 65535, &value));
    CHECK(!parse_long("65536", 1, 65535, &value));
    CHECK(!parse_long("", 1, 65535, &value));
    CHECK(!parse_long("abc", 1, 65535, &value));
    CHECK(!parse_long("80x", 1, 65535, &value));
    CHECK(value == 65535);
}

static void test_load_config(void)
{
    Config config;

    _putenv("MONITOR_HOST=");
    _putenv("MONITOR_PORT=");
    _putenv("MONITOR_INTERVAL_MS=");
    load_config(&config);
    CHECK(strcmp(config.host, "127.0.0.1") == 0);
    CHECK(config.port == 5000);
    CHECK(config.interval_ms == 10000);

    _putenv("MONITOR_HOST=0.0.0.0");
    _putenv("MONITOR_PORT=5050");
    _putenv("MONITOR_INTERVAL_MS=1000");
    load_config(&config);
    CHECK(strcmp(config.host, "0.0.0.0") == 0);
    CHECK(config.port == 5050);
    CHECK(config.interval_ms == 1000);

    /* 正しくない値なら、既定値で動く。 */
    _putenv("MONITOR_PORT=99999");
    _putenv("MONITOR_INTERVAL_MS=999");
    load_config(&config);
    CHECK(config.port == 5000);
    CHECK(config.interval_ms == 10000);
}


/* ---------- 計算 ---------- */

static void test_cpu_usage(void)
{
    Sample before = { 0 };
    Sample after = { 0 };

    before.idle_time = 1000;
    before.kernel_time = 2000;
    before.user_time = 500;

    /* kernel には idle が含まれる。合計 1000 のうち idle 750 なら、25%。 */
    after.idle_time = 1750;
    after.kernel_time = 2800;
    after.user_time = 700;
    CHECK_NEAR(calculate_cpu_usage(&before, &after), 25.0);

    /* idle が増えていなければ、100%。 */
    after.idle_time = before.idle_time;
    CHECK_NEAR(calculate_cpu_usage(&before, &after), 100.0);

    /* 時間が進んでいないときに、0 で割らない。 */
    CHECK_NEAR(calculate_cpu_usage(&before, &before), 0.0);
}

static void test_network_speed(void)
{
    CHECK_NEAR(bytes_to_kbps(1000, 1000 + 20480, 10.0), 2.0);   /* 20KB を 10 秒 */
    CHECK_NEAR(bytes_to_kbps(2000, 1000, 10.0), 0.0);
    CHECK_NEAR(bytes_to_kbps(1000, 2000, 0.0), 0.0);
}

static MIB_IFROW g_rows[4];
static DWORD g_row_count = 0;

static DWORD WINAPI fake_get_if_table(PMIB_IFTABLE table, PULONG size, BOOL order)
{
    ULONG needed = (ULONG)(sizeof(MIB_IFTABLE) + sizeof(g_rows));

    (void)order;

    if (table == NULL || *size < needed)
    {
        *size = needed;
        return ERROR_INSUFFICIENT_BUFFER;
    }

    table->dwNumEntries = g_row_count;
    memcpy(table->table, g_rows, sizeof(MIB_IFROW) * g_row_count);
    return NO_ERROR;
}

static void set_interface(int position, DWORD index, DWORD type, DWORD in, DWORD out)
{
    memset(&g_rows[position], 0, sizeof(g_rows[position]));
    g_rows[position].dwIndex = index;
    g_rows[position].dwType = type;
    g_rows[position].dwOperStatus = MIB_IF_OPER_STATUS_OPERATIONAL;
    g_rows[position].dwInOctets = in;
    g_rows[position].dwOutOctets = out;
}

static void test_network_counter(void)
{
    ULONGLONG rx = 99;
    ULONGLONG tx = 99;

    /* 初めて見た口は、前回の値がないので、足さない。 */
    set_interface(0, 1, MIB_IF_TYPE_ETHERNET, 0xFFFFFF00u, 100);
    set_interface(1, 2, MIB_IF_TYPE_LOOPBACK, 0, 0);
    g_row_count = 2;
    CHECK(get_network_bytes(&rx, &tx) && rx == 0 && tx == 0);

    /* 32 ビットのカウンタが一周しても、差分(256 + 44 = 300)だけ増える。
       ループバックは数えない。 */
    set_interface(0, 1, MIB_IF_TYPE_ETHERNET, 44, 150);
    set_interface(1, 2, MIB_IF_TYPE_LOOPBACK, 5000, 5000);
    CHECK(get_network_bytes(&rx, &tx) && rx == 300 && tx == 50);

    /* 途中で増えた口の、それまでの通信量は、足さない。 */
    set_interface(1, 3, MIB_IF_TYPE_ETHERNET, 1000000, 1000000);
    CHECK(get_network_bytes(&rx, &tx) && rx == 300 && tx == 50);

    set_interface(1, 3, MIB_IF_TYPE_ETHERNET, 1000010, 1000020);
    CHECK(get_network_bytes(&rx, &tx) && rx == 310 && tx == 70);
}


/* ---------- アラート ---------- */

static void test_alert_level(void)
{
    /* 上がるときは、しきい値ちょうどで、すぐ上がる。 */
    CHECK(evaluate_level(69.99, LEVEL_NORMAL) == LEVEL_NORMAL);
    CHECK(evaluate_level(70.0, LEVEL_NORMAL) == LEVEL_WARNING);
    CHECK(evaluate_level(89.99, LEVEL_WARNING) == LEVEL_WARNING);
    CHECK(evaluate_level(90.0, LEVEL_NORMAL) == LEVEL_CRITICAL);

    /* 戻るときは、しきい値より 5 ポイント下がるまで待つ。 */
    CHECK(evaluate_level(65.0, LEVEL_WARNING) == LEVEL_WARNING);
    CHECK(evaluate_level(64.99, LEVEL_WARNING) == LEVEL_NORMAL);
    CHECK(evaluate_level(85.0, LEVEL_CRITICAL) == LEVEL_CRITICAL);
    CHECK(evaluate_level(84.99, LEVEL_CRITICAL) == LEVEL_WARNING);
    CHECK(evaluate_level(10.0, LEVEL_CRITICAL) == LEVEL_NORMAL);
}

static void test_alert_log(void)
{
    AlertLevel level = LEVEL_NORMAL;

    /* 変わったときだけ、1 行書く。70% の前後を行き来しても、増えない。 */
    check_metric_alert("T1", "CPU", 50.0, &level);
    check_metric_alert("T2", "CPU", 71.0, &level);
    check_metric_alert("T3", "CPU", 69.0, &level);
    check_metric_alert("T4", "CPU", 71.0, &level);
    check_metric_alert("T5", "CPU", 95.5, &level);
    check_metric_alert("T6", "CPU", 20.0, &level);

    CHECK_FILE(ALERT_LOG_PATH,
               "timestamp,metric,level,previous_level,value\n"
               "T2,CPU,WARNING,NORMAL,71.00\n"
               "T5,CPU,CRITICAL,WARNING,95.50\n"
               "T6,CPU,NORMAL,CRITICAL,20.00\n");
}


/* ---------- CSV / JSON / 並べ替え ---------- */

static void test_csv_field(void)
{
    FILE *file = fopen("fields.csv", "w");

    CHECK(file != NULL);

    if (file == NULL)
    {
        return;
    }

    write_csv_field(file, "chrome.exe");
    fputc('|', file);
    write_csv_field(file, "a,b.exe");
    fputc('|', file);
    write_csv_field(file, "say \"hi\".exe");
    fclose(file);

    CHECK_FILE("fields.csv", "chrome.exe|\"a,b.exe\"|\"say \"\"hi\"\".exe\"");
}

static const Metrics EXAMPLE = { "2026-09-01 12:00:00", 21.4, 58.2, 71.3, 120.5, 32.8 };

static void test_system_log(void)
{
    /* ヘッダは、最初の 1 回だけ。 */
    log_system_metrics(&EXAMPLE);
    log_system_metrics(&EXAMPLE);

    CHECK_FILE(SYSTEM_LOG_PATH,
               "timestamp,cpu_usage,memory_usage,disk_usage,network_rx_kbps,network_tx_kbps\n"
               "2026-09-01 12:00:00,21.40,58.20,71.30,120.50,32.80\n"
               "2026-09-01 12:00:00,21.40,58.20,71.30,120.50,32.80\n");
}

static void test_json(void)
{
    char json[512];

    format_json(&EXAMPLE, json, sizeof(json));
    CHECK(strcmp(json,
                 "{\"timestamp\":\"2026-09-01 12:00:00\",\"cpu\":21.40,\"memory\":58.20,"
                 "\"disk\":71.30,\"network_rx_kbps\":120.50,\"network_tx_kbps\":32.80}\n") == 0);
}

static void test_ranking_order(void)
{
    static ProcessInfo list[3];

    list[0].memory_mb = 10.0;
    list[1].memory_mb = 300.5;
    list[2].memory_mb = 300.4;
    qsort(list, 3, sizeof(ProcessInfo), compare_memory_desc);

    CHECK_NEAR(list[0].memory_mb, 300.5);
    CHECK_NEAR(list[1].memory_mb, 300.4);
    CHECK_NEAR(list[2].memory_mb, 10.0);
}


/* ---------- 送信 ---------- */

static char g_sent[64];
static int g_sent_length = 0;
static int g_send_limit = 64;   /* これだけ送ったら、失敗する */

/* 1 回に最大 3 バイトしか送らない send()。 */
static int WSAAPI fake_send(SOCKET socket, const char *data, int length, int flags)
{
    int size = length < 3 ? length : 3;

    (void)socket;
    (void)flags;

    if (g_sent_length + size > g_send_limit)
    {
        return SOCKET_ERROR;
    }

    memcpy(g_sent + g_sent_length, data, (size_t)size);
    g_sent_length += size;
    return size;
}

static void test_send_all(void)
{
    CHECK(send_all(0, "0123456789", 10) == 1);
    CHECK(g_sent_length == 10 && memcmp(g_sent, "0123456789", 10) == 0);

    g_sent_length = 0;
    g_send_limit = 5;
    CHECK(send_all(0, "0123456789", 10) == 0);
}


int main(void)
{
    if (!ensure_log_directory())
    {
        return 1;
    }

    test_parse_long();
    test_load_config();
    test_cpu_usage();
    test_network_speed();
    test_network_counter();
    test_alert_level();
    test_alert_log();
    test_csv_field();
    test_system_log();
    test_json();
    test_ranking_order();
    test_send_all();

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

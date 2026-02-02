// log_sink.c - logcat-style sink for ESP_LOG output

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "log_sink.h"
#include "tcp_server.h"

#define LOGCAT_LINE_MAX 256
#define LOGCAT_QUEUE_LEN 32
#define LOGCAT_MAX_BYTES (100 * 1024)
#define LOGCAT_PATH_MAX 128

static vprintf_like_t s_prev_vprintf;
static FILE *s_log_fp;
static size_t s_log_size;
static bool s_tcp_enabled = true;
static bool s_in_vprintf;
static QueueHandle_t s_log_queue;
static bool s_log_open_failed_once;
static int64_t s_last_fsync_us;
static bool s_failed;
static char s_log_path[LOGCAT_PATH_MAX];
static char s_log_prev_path[LOGCAT_PATH_MAX];

typedef struct {
    uint16_t len;
    char line[LOGCAT_LINE_MAX];
} log_msg_t;

static void log_sink_open(void)
{
    if (s_log_fp) return;
    if (s_failed) return;

    struct stat st;
    if (stat(s_log_path, &st) == 0) {
        s_log_size = (size_t)st.st_size;
    } else {
        s_log_size = 0;
    }

    s_log_fp = fopen(s_log_path, "a");
    if (!s_log_fp) {
        s_log_size = 0;
        if (!s_log_open_failed_once) {
            s_log_open_failed_once = true;
            esp_rom_printf("log_sink: failed to open %s\n", s_log_path);
        }
        s_failed = true;
        return;
    }
}

static void log_sink_rotate(void)
{
    if (s_log_fp) {
        fclose(s_log_fp);
        s_log_fp = NULL;
    }
    unlink(s_log_prev_path);
    (void)rename(s_log_path, s_log_prev_path);
    s_log_size = 0;
    s_log_fp = fopen(s_log_path, "w");
}

static void log_sink_write_file(const char *line, size_t len)
{
    if (!line || len == 0) return;
    if (s_failed) return;
    log_sink_open();
    if (!s_log_fp) return;

    if ((s_log_size + len) > LOGCAT_MAX_BYTES) {
        log_sink_rotate();
        if (!s_log_fp) return;
    }

    size_t written = fwrite(line, 1, len, s_log_fp);
    s_log_size += written;
    if (written != len) s_failed = true;
    if (fflush(s_log_fp) != 0) s_failed = true;
}

static void log_sink_send_tcp(const char *line, size_t len)
{
    if (!s_tcp_enabled || !line || len == 0) return;
    (void)send_data_to_socket_nolog((const uint8_t *)line, len);
}

static void log_sink_stream_file_to_tcp(int sock, const char *path)
{
    (void)sock;
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        (void)send_data_to_socket_nolog((const uint8_t *)buf, n);
    }
    fclose(fp);
}

static void log_sink_on_connect(int sock, void *ctx)
{
    (void)ctx;
    // Send stored logs first (prev then current), then continue with live stream.
    //log_sink_stream_file_to_tcp(sock, s_log_prev_path);
    log_sink_stream_file_to_tcp(sock, s_log_path);
}

static void log_sink_console_write(const char *line)
{
    if (!line) return;
    fputs(line, stdout);
}

static void log_sink_task(void *arg)
{
    (void)arg;
    log_msg_t msg;
    for (;;) {
        if (xQueueReceive(s_log_queue, &msg, portMAX_DELAY) == pdTRUE) {
            log_sink_console_write(msg.line);
            log_sink_write_file(msg.line, msg.len);
            log_sink_send_tcp(msg.line, msg.len);
            if (s_log_fp) {
                int64_t now_us = esp_timer_get_time();
                if (s_last_fsync_us == 0 ||
                    (now_us - s_last_fsync_us) >= 1000000) {
                    if (fsync(fileno(s_log_fp)) != 0) s_failed = true;
                    s_last_fsync_us = now_us;
                }
            }
        }
    }
}

static int log_sink_vprintf(const char *fmt, va_list args)
{
    if (!fmt) return 0;
    if (s_failed) return 0;
    if (s_in_vprintf) {
        return 0;
    }

    s_in_vprintf = true;

    char line[LOGCAT_LINE_MAX];
    int n = 0;
    va_list copy_line;
    va_copy(copy_line, args);
    n = vsnprintf(line, sizeof(line), fmt, copy_line);
    va_end(copy_line);

    if (n > 0) {
        size_t len = (size_t)n;
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        if (s_log_queue) {
            log_msg_t msg = {0};
            msg.len = (uint16_t)len;
            memcpy(msg.line, line, len);
            msg.line[len] = '\0';
            (void)xQueueSend(s_log_queue, &msg, 0);
        }
    }

    s_in_vprintf = false;
    return n;
}

static bool log_sink_dir_ready(void)
{
    struct stat st;
    if (stat(CONFIG_ESP_LOGCAT_DIR, &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode);
}

esp_err_t log_sink_init(void)
{
    if (!log_sink_dir_ready()) {
        return ESP_ERR_NOT_FOUND;
    }

    int n = snprintf(s_log_path, sizeof(s_log_path), "%s/logcat.txt",
                     CONFIG_ESP_LOGCAT_DIR);
    if (n < 0 || n >= (int)sizeof(s_log_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    n = snprintf(s_log_prev_path, sizeof(s_log_prev_path), "%s/logcat.prev",
                 CONFIG_ESP_LOGCAT_DIR);
    if (n < 0 || n >= (int)sizeof(s_log_prev_path)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (stat(s_log_path, &(struct stat){0}) == 0) {
        if (s_log_fp) {
            fclose(s_log_fp);
            s_log_fp = NULL;
        }
        unlink(s_log_prev_path);
        (void)rename(s_log_path, s_log_prev_path);
        s_log_size = 0;
    }
    s_log_fp = fopen(s_log_path, "w");
    if (!s_log_fp) {
        s_failed = true;
        return ESP_FAIL;
    }
    s_log_size = 0;

    if (!s_log_queue) {
        s_log_queue = xQueueCreate(LOGCAT_QUEUE_LEN, sizeof(log_msg_t));
    }
    if (!s_log_queue) {
        fclose(s_log_fp);
        s_log_fp = NULL;
        s_failed = true;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(log_sink_task, "log_sink", 4096, NULL, 8, NULL) != pdPASS) {
        fclose(s_log_fp);
        s_log_fp = NULL;
        s_failed = true;
        return ESP_ERR_NO_MEM;
    }

    s_prev_vprintf = esp_log_set_vprintf(log_sink_vprintf);
    tcp_server_set_connect_handler(log_sink_on_connect, NULL);
    if (tcp_server_start() != ESP_OK) {
        s_failed = true;
        return ESP_FAIL;
    }
    return ESP_OK;
}

void log_sink_set_tcp_enabled(bool enabled)
{
    s_tcp_enabled = enabled;
}

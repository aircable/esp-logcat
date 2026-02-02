#include <string.h>
#include <sys/param.h>
#include <sys/time.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_err.h"

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include <lwip/netdb.h>
#include "tcp_server.h"

static const char *TAG = "TCPS";
static const char *TAGC = "TCPC";


///////////   T C P    S E R V E R     ////////////
// global socket (guarded by mutex)
static int sock = -1;
static int listen_sock = -1;
static SemaphoreHandle_t sock_mutex = NULL;
static tcp_rx_handler_t rx_handler = NULL;
static void *rx_ctx = NULL;
static tcp_connect_handler_t conn_handler = NULL;
static void *conn_ctx = NULL;
static TaskHandle_t s_tcp_task = NULL;
static volatile bool s_tcp_stop = false;

static bool set_socket(int new_sock) {
    if (!sock_mutex) {
        sock_mutex = xSemaphoreCreateMutex();
    }
    if (!sock_mutex) {
        return false;
    }
    xSemaphoreTake(sock_mutex, portMAX_DELAY);
    if (sock != -1 && sock != new_sock) {
        shutdown(sock, SHUT_RDWR);
        close(sock);
    }
    sock = new_sock;
    xSemaphoreGive(sock_mutex);
    return true;
}

static int get_socket(void) {
    int s;
    if (!sock_mutex) return -1;
    xSemaphoreTake(sock_mutex, portMAX_DELAY);
    s = sock;
    xSemaphoreGive(sock_mutex);
    return s;
}

static void clear_socket(void) {
    set_socket(-1);
}

esp_err_t tcp_server_start(void)
{
    if (s_tcp_task) {
        return ESP_OK;
    }
    s_tcp_stop = false;
    BaseType_t ok = xTaskCreate(tcp_server_task, "tcp_server", 4096, NULL, 8, &s_tcp_task);
    if (ok != pdPASS) {
        s_tcp_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void tcp_server_stop(void)
{
    s_tcp_stop = true;
    clear_socket();
    if (listen_sock != -1) {
        shutdown(listen_sock, SHUT_RDWR);
        close(listen_sock);
        listen_sock = -1;
    }
    if (s_tcp_task) {
        vTaskDelete(s_tcp_task);
        s_tcp_task = NULL;
    }
    s_tcp_stop = false;
}

void tcp_server_set_rx_handler(tcp_rx_handler_t cb, void *ctx)
{
    rx_handler = cb;
    rx_ctx = ctx;
}

void tcp_server_set_connect_handler(tcp_connect_handler_t cb, void *ctx)
{
    conn_handler = cb;
    conn_ctx = ctx;
}

// sending data back when we know the socket 
static int
send_data_to_socket_internal( const uint8_t* data, size_t len, bool log_errors ){

    int s = get_socket();
    if( s < 0 ){
        return 0;
    }

    // send() can return less bytes than supplied length.
    // Walk-around for robust implementation with a short timeout to avoid stalling producers.
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200 * 1000 };
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    size_t written_total = 0;
    while (written_total < len) {
        int written = send( s, data + written_total, len - written_total, 0 );
        if (written < 0) {
            if (log_errors) {
                ESP_LOGE(TAG, "Error during send: errno %d", errno);
            }
            break;
        } else if (written == 0) {
            break;
        }
        written_total += written;
    }
    return written_total;
}

int
send_data_to_socket( uint8_t* data, size_t len ){
    return send_data_to_socket_internal( data, len, true );
}

int
send_data_to_socket_nolog( const uint8_t* data, size_t len ){
    return send_data_to_socket_internal( data, len, false );
}

void tcp_server_task(void *pvParameters)
{
    char addr_str[16];
    char rx_buffer[ SOCK_BUFF_SIZE ];

    if (!sock_mutex) {
        sock_mutex = xSemaphoreCreateMutex();
    }

    listen_sock = socket( AF_INET, SOCK_STREAM, IPPROTO_IP );
    if (listen_sock < 0) {
        ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
        goto CLEAN_UP;
    }
    ESP_LOGI(TAG, "Socket created");

    struct sockaddr_in dest_addr_ip4;
    dest_addr_ip4.sin_addr.s_addr = htonl( INADDR_ANY ); // is a 32 bit number
    dest_addr_ip4.sin_family = AF_INET;
    int port = CONFIG_ESP_LOGCAT_TCP_PORT;
    dest_addr_ip4.sin_port = htons( port );

    int opt = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    
    int err = bind( listen_sock, (struct sockaddr*)&dest_addr_ip4, sizeof(dest_addr_ip4));
    if (err < 0) {
        ESP_LOGE( TAG, "Socket unable to bind: errno %d", errno );
    }
    ESP_LOGI(TAG, "Socket bound, port %d", port );

    err = listen( listen_sock, 1 );
    if (err != 0) {
        ESP_LOGE(TAG, "Error occurred during listen: errno %d", errno);
        goto CLEAN_UP;
    }

    while (1) {
        if (s_tcp_stop) {
            break;
        }
        ESP_LOGI(TAG, "Socket listening");
        struct sockaddr source_addr; // Large enough for both IPv4 or IPv6
        socklen_t socklen = sizeof(source_addr);

        sock = accept( listen_sock, &source_addr, &socklen );
        if (sock < 0) {
            if (s_tcp_stop) {
                break;
            }
            ESP_LOGE(TAG, "Unable to accept connection: errno %d", errno);
            break; // stop task
        }
        // Get the sender's ip address as string
        //inet_ntoa_r( source_addr.sin_addr, addr_str, sizeof(addr_str) - 1);
        //ESP_LOGI(TAG, "Socket accepted %s, port %d", addr_str, source_addr.sin_port);

        // set a recv timeout to avoid hanging forever
        struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        set_socket(sock);
        if (conn_handler) {
            conn_handler(sock, conn_ctx);
        }

        while (1) {
            if (s_tcp_stop) {
                break;
            }
            int len;
            len = recv(sock, rx_buffer, sizeof(rx_buffer), 0);
            if (len > 0) {
                if (rx_handler) {
                    rx_handler((const uint8_t *)rx_buffer, len, rx_ctx);
                }
            } else if (len == 0) {
                ESP_LOGI(TAG, "Socket closed by peer");
                break;
            } else {
                if (errno == EWOULDBLOCK || errno == EAGAIN) {
                    continue; // timeout, keep listening
                }
                ESP_LOGE(TAG, "Socket recv error: errno %d", errno);
                break;
            }
        }
        // connection closed
        ESP_LOGE(TAG, "Shutting down socket and restarting...");
        shutdown( sock, SHUT_RDWR );
        close( sock );
        clear_socket();
    }
CLEAN_UP:
    // end TCP task
    if (listen_sock != -1) {
        close( listen_sock );
        listen_sock = -1;
    }
    s_tcp_task = NULL;
    vTaskDelete(NULL);
}

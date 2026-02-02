
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "esp_err.h"

#define SOCK_BUFF_SIZE  128

typedef void (*tcp_rx_handler_t)(const uint8_t *data, size_t len, void *ctx);
typedef void (*tcp_connect_handler_t)(int sock, void *ctx);

int send_data_to_socket( uint8_t* data, size_t len );
int send_data_to_socket_nolog( const uint8_t* data, size_t len );
void tcp_server_task(void *pvParameters);
void tcp_server_set_rx_handler(tcp_rx_handler_t cb, void *ctx);
void tcp_server_set_connect_handler(tcp_connect_handler_t cb, void *ctx);
esp_err_t tcp_server_start(void);
void tcp_server_stop(void);

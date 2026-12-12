/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
/*
 * espos_net_tcp_ack_now(): an empty ACK on a socket's connection.
 *
 * The socket API has no way to send one, so this reaches past it into lwIP:
 * the socket's netconn and its pcb (lwip/priv/sockets_priv.h), and
 * tcp_send_empty_ack() (lwip/priv/tcp_priv.h). Both are lwIP internals, used
 * in the TCP/IP thread, where lwIP itself uses them, so that no pcb changes
 * or goes away while this looks at it.
 */
#include "espos_net.h"

#include "esp_netif.h"
#include "lwip/api.h"
#include "lwip/priv/sockets_priv.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcp.h"

static esp_err_t ack_in_tcpip(void *ctx)
{
    const int32_t fd = *(const int32_t *)ctx;
    struct lwip_sock *sock = lwip_socket_dbg_get_socket((int)fd);
    if (!sock || !sock->conn || NETCONNTYPE_GROUP(netconn_type(sock->conn)) != NETCONN_TCP) {
        return ESP_ERR_INVALID_ARG;
    }
    struct tcp_pcb *pcb = sock->conn->pcb.tcp;
    if (!pcb || pcb->state != ESTABLISHED) {
        return ESP_ERR_INVALID_STATE;
    }
    return tcp_send_empty_ack(pcb) == ERR_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t espos_net_tcp_ack_now(int32_t fd)
{
    if (fd < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_netif_tcpip_exec(ack_in_tcpip, &fd);
}

// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * The station's address kept through a short drop.
 *
 * IDF answers every station disconnect with esp_netif_down(), which sets the
 * address to 0.0.0.0, and lwIP then aborts every TCP connection bound to the
 * old one on the spot. A drop of two seconds ended the host link of a Zigbee
 * coordinator 9 ms after it began, though the station came back with the same
 * lease (espos-zigbee-coordinator#39). With a hold the address stays, sends
 * fail at the driver and TCP sends them again after the reconnect.
 *
 * A hold starts on a drop the device did not ask for, while it has an
 * address. It ends at the next association: on the same network the address
 * stays and the lease is checked, on another one it is taken down first. If
 * no association comes within CONFIG_ESPOS_WIFI_KEEP_IP_S, the address is
 * taken down as IDF would have done at the drop. A disconnect the device asks
 * for itself releases it at once, held or not. Split out of port_idf.c so
 * these rules are host-tested; getting one wrong is a device that keeps an
 * address on the wrong network, or one that still drops every connection.
 */

#include "wifi_hold.h"

#include <string.h>

static void end_hold(espos_wifi_hold_t *h)
{
    h->held = false;
    h->gen++;
}

espos_wifi_hold_drop_t espos_wifi_hold_on_drop(espos_wifi_hold_t *h, bool unrequested, bool has_ip,
                                               const char *ssid, uint32_t hold_s)
{
    if (h->held) {
        if (!unrequested) {
            /* A configuration change or the station turned off: the address
             * the hold keeps may not be wanted any more. The state machine
             * also disconnects an attempt that hit wifi.connect_tmo_s, which
             * at its 60 s default comes after a hold has run out; set below
             * the hold, it ends the hold early. */
            end_hold(h);
            return ESPOS_WIFI_HOLD_ENDED;
        }
        return ESPOS_WIFI_HOLD_CONTINUED;
    }
    if (!unrequested || !has_ip || hold_s == 0) {
        return ESPOS_WIFI_HOLD_NO;
    }
    h->held = true;
    h->gen++;
    strncpy(h->ssid, ssid ? ssid : "", sizeof(h->ssid) - 1);
    h->ssid[sizeof(h->ssid) - 1] = '\0';
    return ESPOS_WIFI_HOLD_STARTED;
}

espos_wifi_hold_assoc_t espos_wifi_hold_on_connected(espos_wifi_hold_t *h, const char *ssid)
{
    if (!h->held) {
        return ESPOS_WIFI_HOLD_NONE;
    }
    end_hold(h);
    /* The same SSID is taken as the same network: the lease check that
     * follows is what catches the rare one that is not. */
    return strncmp(h->ssid, ssid ? ssid : "", sizeof(h->ssid) - 1) == 0 ? ESPOS_WIFI_HOLD_RESUME
                                                                        : ESPOS_WIFI_HOLD_RELEASE;
}

bool espos_wifi_hold_on_expired(espos_wifi_hold_t *h, uint32_t gen)
{
    if (!h->held || gen != h->gen) {
        return false;
    }
    end_hold(h);
    return true;
}

bool espos_wifi_hold_on_stop(espos_wifi_hold_t *h)
{
    if (!h->held) {
        return false;
    }
    end_hold(h);
    return true;
}

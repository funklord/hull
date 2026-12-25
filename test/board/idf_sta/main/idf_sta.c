/*
 * idf_sta.c -- an ESP-IDF station for hull's air (test/air_board_test.sh,
 * project.md section 8.2): it reads one line from its console,
 *
 *	MODE SECONDS SSID [PASSWORD]
 *
 * MODE one of h2e (WPA3-SAE by hash-to-element alone), hnp (SAE by
 * hunting and pecking), wpa3 (SAE, either), owe (Opportunistic Wireless
 * Encryption) or wpa2 (WPA2 or better); the SSID with no spaces. It
 * joins with a static 192.168.79.2, as the air's access points run no
 * DHCP, PMF required for the SAE modes and OWE and capable otherwise, and
 * then says each second for SECONDS whether it is joined, at what signal
 * and by which security, and each disconnection's reason as it comes. It
 * ends with "loop end" and then idles, so a test waits for that line.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "driver/uart.h"
#include "esp_vfs_dev.h"

static volatile bool joined;
static volatile int disconnections;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
		esp_wifi_connect();
	} else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
		joined = true;
		printf("event joined\n");
	} else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
		wifi_event_sta_disconnected_t *d = data;

		joined = false;
		disconnections++;
		printf("event disconnected reason %u\n", d->reason);
		esp_wifi_connect();
	}
}

static const char *security(void)
{
	wifi_ap_record_t ap;

	if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
		return "none";
	}
	switch (ap.authmode) {
	case WIFI_AUTH_OPEN: return "open";
	case WIFI_AUTH_WPA2_PSK: return "wpa2";
	case WIFI_AUTH_WPA3_PSK: return "wpa3";
	case WIFI_AUTH_WPA2_WPA3_PSK: return "wpa2-wpa3";
	case WIFI_AUTH_OWE: return "owe";
	default: return "other";
	}
}

static int rssi(void)
{
	wifi_ap_record_t ap;

	return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

void app_main(void)
{
	char line[160], mode[8] = "", ssid[33] = "", password[65] = "";
	int seconds = 0;
	wifi_config_t config = { 0 };
	esp_netif_ip_info_t ip = { 0 };
	esp_netif_t *netif;

	ESP_ERROR_CHECK(nvs_flash_init());
	ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0));
	esp_vfs_dev_uart_use_driver(UART_NUM_0);
	setvbuf(stdin, NULL, _IONBF, 0);
	printf("idf_sta: ready\n");
	while (fgets(line, sizeof(line), stdin) == NULL ||
	       sscanf(line, "%7s %d %32s %64s", mode, &seconds, ssid, password) < 3) {
		vTaskDelay(pdMS_TO_TICKS(100));
	}
	printf("idf_sta: %s for %d s on %s\n", mode, seconds, ssid);

	ESP_ERROR_CHECK(esp_netif_init());
	ESP_ERROR_CHECK(esp_event_loop_create_default());
	netif = esp_netif_create_default_wifi_sta();
	esp_netif_dhcpc_stop(netif);
	esp_netif_str_to_ip4("192.168.79.2", &ip.ip);
	esp_netif_str_to_ip4("255.255.255.0", &ip.netmask);
	esp_netif_str_to_ip4("192.168.79.1", &ip.gw);
	ESP_ERROR_CHECK(esp_netif_set_ip_info(netif, &ip));
	wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
	ESP_ERROR_CHECK(esp_wifi_init(&init));
	ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));

	strncpy((char *)config.sta.ssid, ssid, sizeof(config.sta.ssid));
	strncpy((char *)config.sta.password, password, sizeof(config.sta.password));
	config.sta.pmf_cfg.capable = true;
	config.sta.pmf_cfg.required = strcmp(mode, "wpa2") != 0;
	config.sta.threshold.authmode = WIFI_AUTH_WPA3_PSK;
	if (!strcmp(mode, "h2e")) {
		config.sta.sae_pwe_h2e = WPA3_SAE_PWE_HASH_TO_ELEMENT;
	} else if (!strcmp(mode, "hnp")) {
		config.sta.sae_pwe_h2e = WPA3_SAE_PWE_HUNT_AND_PECK;
	} else if (!strcmp(mode, "wpa3")) {
		config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
	} else if (!strcmp(mode, "owe")) {
		config.sta.threshold.authmode = WIFI_AUTH_OWE;
		config.sta.owe_enabled = 1;
	} else {
		config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
	}
	ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
	ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
	ESP_ERROR_CHECK(esp_wifi_start());

	for (int i = 0; i < seconds; i++) {
		printf("t=%d wifi %s %d %s %d\n", i, joined ? "True" : "False", joined ? rssi() : 0,
		       joined ? security() : "none", disconnections);
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
	printf("loop end\n");
	for (;;) {
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}

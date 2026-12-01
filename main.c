
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/logging/log.h>

#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/socket.h>

#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <stdint.h>

LOG_MODULE_REGISTER(mq2_monitor, LOG_LEVEL_INF);

/* =========================================
   WIFI CONFIGURATION
   ========================================= */

#define WIFI_SSID       "Gaisano Mall"
#define WIFI_PASSWORD   "012345678"

/* =========================================
   PC DASHBOARD CONFIGURATION
   ========================================= */

#define PC_IP           "10.97.217.215"
#define PC_PORT         5000

/* =========================================
   ADC CONFIGURATION
   ========================================= */

#define ADC_NODE DT_PATH(zephyr_user)

static const struct adc_dt_spec mq2_adc =
    ADC_DT_SPEC_GET(ADC_NODE);

/* =========================================
   BASELINE CALIBRATION
   ========================================= */

#define BASELINE_SAMPLE_COUNT 10

static int sensor_baseline = 0;
static uint32_t baseline_sum = 0;
static int baseline_count = 0;
static bool baseline_ready = false;

/* =========================================
   WIFI SYNCHRONIZATION
   ========================================= */

static K_SEM_DEFINE(wifi_connected, 0, 1);

static int wifi_status = -1;

/* =========================================
   WIFI EVENT HANDLER
   ========================================= */

static void wifi_event_handler(
    struct net_mgmt_event_callback *cb,
    uint64_t event,
    struct net_if *iface)
{
    ARG_UNUSED(iface);

    if (event == NET_EVENT_WIFI_CONNECT_RESULT) {

        const struct wifi_status *status = cb->info;

        if (status == NULL) {
            LOG_ERR("No Wi-Fi status received");
            wifi_status = -1;
        }
        else if (status->status == WIFI_STATUS_CONN_SUCCESS) {
            LOG_INF("Wi-Fi connected successfully");
            wifi_status = 0;
        }
        else {
            LOG_ERR("Wi-Fi connection failed");
            wifi_status = -1;
        }

        k_sem_give(&wifi_connected);
    }
}

/* =========================================
   CONNECT TO WIFI
   ========================================= */

static int connect_wifi(void)
{
    struct net_if *iface = net_if_get_default();

    if (iface == NULL) {
        LOG_ERR("Network interface not found");
        return -ENODEV;
    }

    static struct net_mgmt_event_callback wifi_cb;

    net_mgmt_init_event_callback(
        &wifi_cb,
        wifi_event_handler,
        NET_EVENT_WIFI_CONNECT_RESULT
    );

    net_mgmt_add_event_callback(&wifi_cb);

    struct wifi_connect_req_params params = {
        .ssid = (const uint8_t *)WIFI_SSID,
        .ssid_length = strlen(WIFI_SSID),

        .psk = (const uint8_t *)WIFI_PASSWORD,
        .psk_length = strlen(WIFI_PASSWORD),

        .security = WIFI_SECURITY_TYPE_PSK,
        .channel = WIFI_CHANNEL_ANY,
        .band = WIFI_FREQ_BAND_2_4_GHZ
    };

    LOG_INF("Connecting to Wi-Fi: %s", WIFI_SSID);

    int ret = net_mgmt(
        NET_REQUEST_WIFI_CONNECT,
        iface,
        &params,
        sizeof(params)
    );

    if (ret < 0) {
        LOG_ERR("Wi-Fi request failed: %d", ret);
        return ret;
    }

    ret = k_sem_take(
        &wifi_connected,
        K_SECONDS(60)
    );

    if (ret < 0) {
        LOG_ERR("Wi-Fi connection timeout");
        return ret;
    }

    if (wifi_status != 0) {
        LOG_ERR("Unable to connect to Wi-Fi");
        return -ECONNREFUSED;
    }

    LOG_INF("Wi-Fi connection established");

    return 0;
}

/* =========================================
   WAIT FOR DHCP IP ADDRESS
   ========================================= */

static int wait_for_ip(void)
{
    struct net_if *iface = net_if_get_default();

    if (iface == NULL) {
        LOG_ERR("Network interface not found");
        return -ENODEV;
    }

    for (int i = 0; i < 30; i++) {

        struct net_in_addr *addr =
            net_if_ipv4_get_global_addr(
                iface,
                NET_ADDR_PREFERRED
            );

        if (addr != NULL) {
            LOG_INF("ESP32 received an IPv4 address");
            return 0;
        }

        LOG_INF("Waiting for DHCP address...");

        k_sleep(K_SECONDS(1));
    }

    LOG_ERR("DHCP address timeout");

    return -ETIMEDOUT;
}

/* =========================================
   SEND DATA TO PC DASHBOARD
   ========================================= */

static int send_to_pc(int raw_adc)
{
    int sock;
    int ret;

    struct sockaddr_in server = {
        .sin_family = AF_INET,
        .sin_port = htons(PC_PORT)
    };

    ret = net_addr_pton(
        AF_INET,
        PC_IP,
        &server.sin_addr
    );

    if (ret < 0) {
        LOG_ERR("Invalid PC IP address");
        return ret;
    }

    sock = zsock_socket(
        AF_INET,
        SOCK_STREAM,
        IPPROTO_TCP
    );

    if (sock < 0) {
        LOG_ERR("Socket creation failed: %d", errno);
        return -errno;
    }

    ret = zsock_connect(
        sock,
        (struct sockaddr *)&server,
        sizeof(server)
    );

    if (ret < 0) {
        LOG_ERR("PC connection failed: %d", errno);
        zsock_close(sock);
        return -errno;
    }

    char body[64];

    int body_length = snprintf(
        body,
        sizeof(body),
        "{\"raw_adc\":%d}",
        raw_adc
    );

    if (body_length < 0 || body_length >= sizeof(body)) {
        zsock_close(sock);
        return -EINVAL;
    }

    char request[512];

    int length = snprintf(
        request,
        sizeof(request),
        "POST /sensor HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        PC_IP,
        PC_PORT,
        body_length,
        body
    );

    if (length < 0 || length >= sizeof(request)) {
        zsock_close(sock);
        return -EINVAL;
    }

    ret = zsock_send(
        sock,
        request,
        length,
        0
    );

    if (ret < 0) {
        LOG_ERR("Sending data failed: %d", errno);
        zsock_close(sock);
        return -errno;
    }

    if (ret != length) {
        LOG_ERR("Incomplete HTTP transmission");
        zsock_close(sock);
        return -EIO;
    }

    LOG_INF("Data transmitted to PC");

    zsock_close(sock);

    return 0;
}

/* =========================================
   MAIN APPLICATION
   ========================================= */

int main(void)
{
    int ret;
    int16_t sample_buffer;

    struct adc_sequence sequence = {
        .buffer = &sample_buffer,
        .buffer_size = sizeof(sample_buffer),
        .resolution = 12
    };

    LOG_INF("================================");
    LOG_INF("MQ-2 WIFI MONITORING SYSTEM");
    LOG_INF("================================");

    /* Check ADC device */

    if (!adc_is_ready_dt(&mq2_adc)) {
        LOG_ERR("ADC device is not ready");
        return 0;
    }

    /* Configure ADC */

    ret = adc_channel_setup_dt(&mq2_adc);

    if (ret < 0) {
        LOG_ERR("ADC setup failed: %d", ret);
        return 0;
    }

    LOG_INF("ADC initialized successfully");

    /* Connect to Wi-Fi */

    ret = connect_wifi();

    if (ret < 0) {
        LOG_ERR("Wi-Fi initialization failed");
        return 0;
    }

    /* Wait for DHCP */

    ret = wait_for_ip();

    if (ret < 0) {
        LOG_ERR("Network initialization failed");
        return 0;
    }

    LOG_INF("System started successfully");

    LOG_INF(
        "PC Dashboard: http://%s:%d",
        PC_IP,
        PC_PORT
    );

    /* Continuous sensor monitoring */

    while (1) {

        ret = adc_sequence_init_dt(
            &mq2_adc,
            &sequence
        );

        if (ret == 0) {

            ret = adc_read_dt(
                &mq2_adc,
                &sequence
            );
        }

        if (ret == 0) {

            int raw_adc = sample_buffer;
            int adjusted_adc = 0;

            LOG_INF(
                "Raw MQ-2 ADC Reading: %d",
                raw_adc
            );

            /* BASELINE CALIBRATION */

            if (!baseline_ready) {

                baseline_sum += raw_adc;
                baseline_count++;

                LOG_INF(
                    "Calibrating baseline: %d/%d",
                    baseline_count,
                    BASELINE_SAMPLE_COUNT
                );

                if (baseline_count >= BASELINE_SAMPLE_COUNT) {

                    sensor_baseline =
                        baseline_sum / BASELINE_SAMPLE_COUNT;

                    baseline_ready = true;

                    LOG_INF(
                        "Baseline calibration complete!"
                    );

                    LOG_INF(
                        "Sensor baseline: %d",
                        sensor_baseline
                    );
                }

                /* Display zero during calibration */
                adjusted_adc = 0;
            }
            else {

                /* Subtract baseline from actual reading */

                adjusted_adc = raw_adc - sensor_baseline;

                if (adjusted_adc < 0) {
                    adjusted_adc = 0;
                }
            }

            LOG_INF(
                "Adjusted MQ-2 ADC Reading: %d",
                adjusted_adc
            );

            /* Send adjusted reading to PC */

            ret = send_to_pc(adjusted_adc);

            if (ret == 0) {
                LOG_INF("Data successfully sent");
            }
            else {
                LOG_ERR(
                    "Data transmission failed: %d",
                    ret
                );
            }

        }
        else {

            LOG_ERR(
                "ADC reading failed: %d",
                ret
            );
        }

        /* One-second monitoring interval */

        k_sleep(K_SECONDS(1));
    }

    return 0;
}


#include <stdio.h>
#include <strings.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "ota_manager.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_app_desc.h"
#include "cJSON.h"
#include "device_manager.h"
#include "app_context.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "psa/crypto.h"
#include "storage.h"


#define OTA_KEY_STATUS   "ota_st"
#define OTA_KEY_FROM     "ota_from"
#define OTA_KEY_TO       "ota_to"
#define OTA_KEY_ERROR    "ota_err"

#define OTA_CONFIRM_DEADLINE_US  (15ULL * 60 * 1000000)   /* 15 minutes */

typedef struct{
    char status[16];
    char from[32];
    char to[32];
    char error[40];
} ota_report_t;

static esp_timer_handle_t   s_deadline_timer = NULL;

#define OTA_VERSION_URL CONFIG_APP_OTA_VERSION_URI
#define OTA_MAX_RESP_LEN 1024
#define OTA_CHECK_INTERVAL_US (60ULL * 1000000)  // 1 min for testing
//#define OTA_CHECK_INTERVAL_US (2ULL * 60 * 60 * 1000000)  // 2 Hrs

static const char *TAG = "ota_mgr";

typedef struct {
    bool update;         // TRUE update required / FALSE update not required
    char version[32];
    char url[256];
    int size;
    char sha256[65];
} ota_update_info_t;
static char s_resp_buf[OTA_MAX_RESP_LEN];

static TaskHandle_t       s_ota_task  = NULL;
static esp_timer_handle_t s_ota_timer = NULL;
static bool               s_started   = false;


static void ota_task(void *arg);
static void ota_timer_cb(void *arg);
static void ota_check_for_update(void);
static void ota_evaluate_boot_state(void);

esp_err_t xOtaManagerInit(void)
{
    ota_evaluate_boot_state();

    xTaskCreate(ota_task, "ota_task", 8192, NULL, 4, &s_ota_task);

    const esp_timer_create_args_t timer_args = {
        .callback = ota_timer_cb,
        .name     = "ota_timer",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_ota_timer));

    ESP_LOGI(TAG, "OTA manager ready, waiting for Wi-Fi");
    return ESP_OK;
}

static void ota_storage_read(const char *key, char *buf, size_t len)
{
    if (xStorageGet(key, buf, len) != ESP_OK) {
        buf[0] = '\0';   /* missing key = empty */
    }
}

static void ota_save_report(const char *status, const char *from,
                            const char *to, const char *error)
{
    if (xStorageSet(OTA_KEY_FROM, from)     != ESP_OK ||
        xStorageSet(OTA_KEY_TO, to)         != ESP_OK ||
        xStorageSet(OTA_KEY_ERROR, error)   != ESP_OK ||
        xStorageSet(OTA_KEY_STATUS, status) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save OTA report '%s'", status);
    }
}

static bool ota_is_pending_verify(void)
{
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    return esp_ota_get_state_partition(running, &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

static void ota_deadline_cb(void *arg)
{
    ESP_LOGE(TAG, "New firmware not confirmed in time, rolling back!");
    esp_ota_mark_app_invalid_rollback_and_reboot();
}

static void ota_evaluate_boot_state(void)
{
    char status[16];
    char to[32];
    const char *running_ver = esp_app_get_description()->version;

    ota_storage_read(OTA_KEY_STATUS, status, sizeof(status));
    ota_storage_read(OTA_KEY_TO, to, sizeof(to));

    
    if (strcmp(status, "pending") == 0 && strcmp(to, running_ver) != 0) {
        ESP_LOGW(TAG, "Update to %s was rolled back, running %s", to, running_ver);
        ota_save_report("rolled_back", running_ver, to, "not_confirmed");
    }

    if (ota_is_pending_verify()) {
        const esp_timer_create_args_t args = {
            .callback = ota_deadline_cb,
            .name     = "ota_deadline",
        };
        if (esp_timer_create(&args, &s_deadline_timer) == ESP_OK) {
            esp_timer_start_once(s_deadline_timer, OTA_CONFIRM_DEADLINE_US);
            ESP_LOGW(TAG, "Firmware %s unconfirmed: must reach server within 15 min",
                     running_ver);
        }
    }
}

static void ota_load_report(ota_report_t *r)
{
    ota_storage_read(OTA_KEY_STATUS, r->status, sizeof(r->status));
    ota_storage_read(OTA_KEY_FROM,   r->from,   sizeof(r->from));
    ota_storage_read(OTA_KEY_TO,     r->to,     sizeof(r->to));
    ota_storage_read(OTA_KEY_ERROR,  r->error,  sizeof(r->error));

    if (ota_is_pending_verify() || strcmp(r->status, "pending") == 0) {
        strlcpy(r->status, "success", sizeof(r->status));
        strlcpy(r->to, esp_app_get_description()->version, sizeof(r->to));
        r->error[0] = '\0';
    } else if (r->status[0] == '\0') {
        strlcpy(r->status, "none", sizeof(r->status));
    }
}

static char *ota_build_request_json(const ota_report_t *r)
{
    app_context_t *ctx = xAppContextGet();
    if (ctx == NULL) {
        ESP_LOGE(TAG, "App context not available");
        return NULL;
    }

    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *root = cJSON_CreateObject();
    if(root == NULL)
    {
        return NULL;
    }

    cJSON_AddStringToObject(root, "model", modelId);
    cJSON_AddStringToObject(root, "current_version", app->version);
    cJSON_AddStringToObject(root, "device_id", ctx->deviceId);   
    cJSON_AddStringToObject(root, "update_status", r->status);
    cJSON_AddStringToObject(root, "update_from",   r->from);
    cJSON_AddStringToObject(root, "update_to",     r->to);
    cJSON_AddStringToObject(root, "update_error",  r->error);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static void ota_after_successful_check(const ota_report_t *r)
{
    if (ota_is_pending_verify()) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to confirm firmware: %s", esp_err_to_name(err));
            return;   /* keep the report so it's sent again next time */
        }
        if (s_deadline_timer != NULL) {
            esp_timer_stop(s_deadline_timer);
        }
        ESP_LOGI(TAG, "Firmware %s confirmed valid, rollback cancelled",
                 esp_app_get_description()->version);
    }

    if (strcmp(r->status, "none") != 0) {
        ota_save_report("none", "", "", "");
        ESP_LOGI(TAG, "Status '%s' delivered to server, cleared", r->status);
    }
}

static esp_err_t ota_https_post(const char *url, const char *body, char *resp, size_t resp_len)
{
    esp_err_t err = ESP_OK;
    int body_len = strlen(body);
    int total = 0;
    int n = 0;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "HTTP client init failed");
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");

    /* 1. Connect (DNS + TLS handshake + certificate check happen here) */
    err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Connection failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    /* 2. Send the JSON body */
    if (esp_http_client_write(client, body, body_len) != body_len) {
        ESP_LOGE(TAG, "Failed to send request body");
        err = ESP_FAIL;
        goto cleanup;
    }
     /* 3. Read status line + headers */
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGE(TAG, "Server returned HTTP %d", status);
        err = ESP_FAIL;
        goto cleanup;
    }
    /* 4. Read the body into resp, leaving room for '\0' */
    while ((n = esp_http_client_read(client, resp + total,
                                     resp_len - 1 - total)) > 0) {
        total += n;
        if (total >= (int)resp_len - 1) {
            ESP_LOGE(TAG, "Response larger than %d bytes", (int)resp_len - 1);
            err = ESP_ERR_INVALID_SIZE;
            goto cleanup;
        }
    }
    if (n < 0) {
        ESP_LOGE(TAG, "Error reading response");
        err = ESP_FAIL;
        goto cleanup;
    }
    resp[total] = '\0';

cleanup:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static esp_err_t ota_parse_response(const char *json, ota_update_info_t *info)
{
    esp_err_t err = ESP_FAIL;
    const cJSON *item;

    memset(info, 0, sizeof(*info));

    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        ESP_LOGE(TAG, "Response is not valid JSON");
        return ESP_FAIL;
    }

    item = cJSON_GetObjectItem(root, "update");
    if (!cJSON_IsBool(item)) {
        ESP_LOGE(TAG, "Missing or invalid 'update' field");
        goto out;
    }
    info->update = cJSON_IsTrue(item);

    if (!info->update) {
        err = ESP_OK;     
        goto out;
    }

    item = cJSON_GetObjectItem(root, "version");
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= sizeof(info->version)) {
        ESP_LOGE(TAG, "Missing or invalid 'version'");
        goto out;
    }
    strlcpy(info->version, item->valuestring, sizeof(info->version));

    item = cJSON_GetObjectItem(root, "url");
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= sizeof(info->url)) {
        ESP_LOGE(TAG, "Missing or invalid 'url'");
        goto out;
    }
    strlcpy(info->url, item->valuestring, sizeof(info->url));

    item = cJSON_GetObjectItem(root, "size");
    if (!cJSON_IsNumber(item) || item->valueint <= 0) {
        ESP_LOGE(TAG, "Missing or invalid 'size'");
        goto out;
    }
    info->size = item->valueint;

    item = cJSON_GetObjectItem(root, "sha256");
    if (!cJSON_IsString(item) || strlen(item->valuestring) != 64) {
        ESP_LOGE(TAG, "Missing or invalid 'sha256' (must be 64 hex chars)");
        goto out;
    }
    strlcpy(info->sha256, item->valuestring, sizeof(info->sha256));

    err = ESP_OK;

out:
    cJSON_Delete(root);
    return err;
}

static int ota_compare_versions(const char *a, const char *b)
{
    int a_maj, a_min, a_pat, b_maj, b_min, b_pat;

    if (sscanf(a, "%d.%d.%d", &a_maj, &a_min, &a_pat) != 3 ||
        sscanf(b, "%d.%d.%d", &b_maj, &b_min, &b_pat) != 3) {
        return -1000;
    }

    if (a_maj != b_maj) return a_maj - b_maj;
    if (a_min != b_min) return a_min - b_min;
    return a_pat - b_pat;
}

static esp_err_t ota_verify_sha256(const esp_partition_t *part, size_t len,
                                   const char *expected_hex)
{
    static uint8_t buf[1024];
    uint8_t hash[32];
    size_t hash_len = 0;
    char hash_hex[65];
    esp_err_t err = ESP_OK;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;

    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "SHA-256 init failed");
        return ESP_FAIL;
    }

    for (size_t offset = 0; offset < len; offset += sizeof(buf)) {
        size_t chunk = (len - offset < sizeof(buf)) ? (len - offset) : sizeof(buf);

        err = esp_partition_read(part, offset, buf, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Flash read failed at 0x%x", (unsigned)offset);
            psa_hash_abort(&op);
            return err;
        }
        if (psa_hash_update(&op, buf, chunk) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return ESP_FAIL;
        }
    }

    if (psa_hash_finish(&op, hash, sizeof(hash), &hash_len) != PSA_SUCCESS) {
        return ESP_FAIL;
    }

    for (int i = 0; i < 32; i++) {
        sprintf(&hash_hex[i * 2], "%02x", hash[i]);
    }
    hash_hex[64] = '\0';

    if (strcasecmp(hash_hex, expected_hex) != 0) {
        ESP_LOGE(TAG, "SHA-256 mismatch!");
        ESP_LOGE(TAG, "  expected: %s", expected_hex);
        ESP_LOGE(TAG, "  got:      %s", hash_hex);
        return ESP_ERR_INVALID_CRC;
    }

    ESP_LOGI(TAG, "SHA-256 verified");
    return ESP_OK;
}

static esp_err_t ota_download_and_apply(const ota_update_info_t *info)
{
    esp_err_t err;
    esp_https_ota_handle_t handle = NULL;
    esp_app_desc_t new_desc;

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if(target == NULL)
    {
        ESP_LOGE(TAG, "No OTA partition available");
        return ESP_FAIL;
    }

    if((size_t)info->size > target->size){
        ESP_LOGE(TAG, "Image (%d bytes) larger than slot %s (%u bytes)",
                 info->size, target->label, (unsigned)target->size);
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGI(TAG, "Writing to partition %s at 0x%08x",
             target->label, (unsigned)target->address);
    
    esp_http_client_config_t http_cfg = {
        .url               = info->url,
        .timeout_ms        = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };         

    /* 1. Connect and start the download */
    err = esp_https_ota_begin(&ota_cfg, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        return err;
    }
    /* 2. Check the image header matches what the server promised */
    err = esp_https_ota_get_img_desc(handle, &new_desc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Couldn't read image header");
        goto abort;
    }
    if (strcmp(new_desc.version, info->version) != 0) {
        ESP_LOGE(TAG, "Image version %s doesn't match server's %s",
                 new_desc.version, info->version);
        err = ESP_ERR_INVALID_VERSION;
        goto abort;
    }
    /* 3. Download, logging progress every 10% */
    int last_pct = -10;
    do {
        err = esp_https_ota_perform(handle);
        int pct = esp_https_ota_get_image_len_read(handle) * 100 / info->size;
        if (pct >= last_pct + 10) {
            ESP_LOGI(TAG, "Downloaded %d%%", pct);
            last_pct = pct;
        }
    } while (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS);

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(handle)) {
        ESP_LOGE(TAG, "Download failed: %s", esp_err_to_name(err));
        err = (err != ESP_OK) ? err : ESP_FAIL;
        goto abort;
    }
    /* 4. Check the size matches */
    int received = esp_https_ota_get_image_len_read(handle);
    if (received != info->size) {
        ESP_LOGE(TAG, "Size mismatch: got %d, expected %d", received, info->size);
        err = ESP_ERR_INVALID_SIZE;
        goto abort;
    }
    /* 5. Verify SHA-256 of what is actually in flash */
    err = ota_verify_sha256(target, received, info->sha256);
    if (err != ESP_OK) {
        goto abort;
    }
    /* 6. Validate image and set it as the boot partition */
    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA finish failed: %s", esp_err_to_name(err));
        return err;   /* finish() frees the handle itself, even on failure */
    }

    ESP_LOGI(TAG, "Update to %s installed, boot partition set", info->version);
    return ESP_OK;

abort:
    esp_https_ota_abort(handle);
    return err;
}

static void ota_check_for_update(void)
{
    ESP_LOGI(TAG, "Checking for update...");

    /* 1. Build request including last update status */
    ota_report_t report;
    ota_load_report(&report);

    char *body = ota_build_request_json(&report);
    if (body == NULL) {
        ESP_LOGE(TAG, "Failed to build request");
        return;
    }
    ESP_LOGI(TAG, "Request: %s", body);

    /* 2. Ask the server */
    esp_err_t err = ota_https_post(OTA_VERSION_URL, body,
                                  s_resp_buf, sizeof(s_resp_buf));
    cJSON_free(body);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Version check failed, will retry at next interval");
        return;
    }
    ESP_LOGI(TAG, "Response: %s", s_resp_buf);

    ota_update_info_t info;
    if (ota_parse_response(s_resp_buf, &info) != ESP_OK) {
        return;
    }

    /* 3. Server reached: confirm new firmware, clear delivered status */
    ota_after_successful_check(&report);

    if (!info.update) {
        ESP_LOGI(TAG, "Firmware is up to date");
        return;
    }

    /* 4. Decide whether to accept the offered version */
    const char *current = esp_app_get_description()->version;
    ESP_LOGI(TAG, "Server offers %s (%d bytes)", info.version, info.size);

    int cmp = ota_compare_versions(info.version, current);
    if (cmp == -1000) {
        ESP_LOGE(TAG, "Can't parse versions '%s' / '%s', skipping",
                 info.version, current);
        return;
    }
    if (cmp <= 0) {
        ESP_LOGW(TAG, "Offered %s is not newer than %s, skipping",
                 info.version, current);
        return;
    }

    /* Don't retry a version that already failed its self-test */
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t invalid_desc;
    if (invalid != NULL &&
        esp_ota_get_partition_description(invalid, &invalid_desc) == ESP_OK &&
        strcmp(invalid_desc.version, info.version) == 0) {
        ESP_LOGW(TAG, "%s was rolled back before, skipping", info.version);
        return;
    }

    /* 5. Download, verify, install */
    ESP_LOGI(TAG, "Updating %s -> %s", current, info.version);
    err = ota_download_and_apply(&info);
    if (err != ESP_OK) {
        ota_save_report("failed", current, info.version, esp_err_to_name(err));
        ESP_LOGW(TAG, "Update failed, staying on %s", current);
        return;
    }

    /* 6. Remember what we're doing, then reboot */
    ota_save_report("pending", current, info.version, "");
    ESP_LOGI(TAG, "Rebooting into new firmware...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void ota_timer_cb(void *arg)
{
    xTaskNotifyGive(s_ota_task);
}

static void ota_task(void *arg)
{
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        ota_check_for_update();
    }
}

void ota_manager_on_wifi_connected(void)
{
    if (s_ota_task == NULL || s_started) {
        return;   /* not initialised yet, or already running */
    }
    s_started = true;

    ESP_LOGI(TAG, "Wi-Fi up: first check now, then every 2 h");
    xTaskNotifyGive(s_ota_task);     
    ESP_ERROR_CHECK(
        esp_timer_start_periodic(s_ota_timer, OTA_CHECK_INTERVAL_US)); 
}


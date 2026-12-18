#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <sys/time.h>
#include "string.h"
#include <esp_log.h>
#include <esp_err.h>
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_now.h"
#include "esp_sleep.h"
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
 
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include <hx711.h>
#include <mpu6050.h>
 

#define WAKEUP_PIN              GPIO_NUM_4
#define MPU_ADDR                MPU6050_I2C_ADDRESS_LOW
#define I2C_SDA_PIN             9
#define I2C_SCL_PIN             8
#define HX711_DOUT_PIN          2
#define HX711_SCK_PIN           3
#define HX711_SCALE_FACTOR      (-491.0f)
 
#define WALK_CONFIRM_SEC        10  
#define MAX_IDLE_DURING_CONFIRM 9   
#define IDLE_END_AT_HOME_SEC    25  
#define CHECK_INTERVAL_MS       2000 
 
#define BOARD_ID 1
#define MAX_CHANNEL 13
unsigned long start;

uint8_t serverAdress[] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};

uint8_t clientMacAdress[6];

static uint8_t peer_mac[6] = {0x3C, 0xDC, 0x75, 0x5D, 0xAB, 0x38};
 
static const char *TAG = "HONDENRIEM";
int chan;
typedef struct struct_pairing{
    uint8_t msgType;
    uint8_t id;
    uint8_t macAddr[6];
    uint8_t channel;
}struct_pairing;

struct_pairing pairingData;

enum PairingStatus {NOT_PAIRED, PAIR_REQUEST, PAIR_REQUESTED, PAIR_PAIRED,};
enum PairingStatus PairingStatus = NOT_PAIRED;

enum MessageType {PAIRING, DATA,};
enum MessageType messageType;

#ifdef SAVE_CHANNEL
  int lastChannel;
#endif
int channel =1;

typedef enum {
    PKT_TYPE_HEARTBEAT    = 1, 
    PKT_TYPE_WALK_STARTED = 2, 
    PKT_TYPE_WALK_SUMMARY = 3  
} packet_type_t;
 

typedef struct __attribute__((packed)) {
    uint8_t  type;                
    uint32_t walk_id;            
    uint32_t duration_sec;        
    uint32_t seconds_ago_started; 
    uint8_t  is_walking;         
} leash_packet_t;
 
leash_packet_t incomingReadings;
leash_packet_t outgoingSetpoints;
struct_pairing pairingData;
RTC_SLOW_ATTR static uint32_t rtc_walk_counter = 0;
 

static mpu6050_dev_t mpu_dev;
static hx711_t hx711_dev = {
    .dout   = HX711_DOUT_PIN,
    .pd_sck = HX711_SCK_PIN,
    .gain   = HX711_GAIN_A_64
};
 
static SemaphoreHandle_t espnow_send_sem = NULL;
static volatile esp_now_send_status_t last_send_status = ESP_NOW_SEND_FAIL;
 

static int64_t get_time_sec(void)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    return (int64_t)now.tv_sec;
}
 



static esp_err_t mpu_write_reg(i2c_dev_t *d, uint8_t reg, uint8_t val)
{
    I2C_DEV_TAKE_MUTEX(d);
    I2C_DEV_CHECK(d, i2c_dev_write_reg(d, reg, &val, 1));
    I2C_DEV_GIVE_MUTEX(d);
    return ESP_OK;
}
 
static esp_err_t mpu_read_reg(i2c_dev_t *d, uint8_t reg, uint8_t *val)
{
    I2C_DEV_TAKE_MUTEX(d);
    I2C_DEV_CHECK(d, i2c_dev_read_reg(d, reg, val, 1));
    I2C_DEV_GIVE_MUTEX(d);
    return ESP_OK;
}


void addPeer( uint8_t *mac_addr, uint8_t chan)
{
    esp_now_peer_info_t peer = {0};
    ESP_ERROR_CHECK(esp_wifi_set_channel(chan, WIFI_SECOND_CHAN_NONE));
    esp_now_del_peer(mac_addr);
    memset(&peer, 0, sizeof(esp_now_peer_info_t));
    peer.channel = chan;
    peer.encrypt = false;
    memcpy(peer.peer_addr, mac_addr, sizeof(uint8_t[6]));
    if(esp_now_add_peer(&peer) !=ESP_OK)
    {
        ESP_LOGI(TAG, "Failed to add peer");
        return;
    }
    memcpy(serverAdress, mac_addr, sizeof(uint8_t[6]));

   
   





}

static void esp_now_send_cb(const wifi_tx_info_t *tx_info, esp_now_send_status_t status)
{
    last_send_status = status;
    if (espnow_send_sem != NULL) {
        xSemaphoreGive(espnow_send_sem);
    }
}

void printMAC(const uint8_t * mac_addr)
{
    char macStr[18];
    snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x", mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3],mac_addr[4],mac_addr[5]);
    ESP_LOGI(TAG,"%s", macStr);
}


static void esp_now_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
    ESP_LOGI(TAG,"Packet received with ");
    ESP_LOGI(TAG, "data size = ");
    ESP_LOGI(TAG, "%s", sizeof(data));
    uint8_t type = data[0];
    if(type == PAIRING)
    {
        memcpy(&pairingData, data, sizeof(data));
        if (pairingData.id ==0){
            ESP_LOGI(TAG,"Pairing done for MAC Address: ");
            printMAC(pairingData.macAddr);
            ESP_LOGI(TAG," on channel " );
            ESP_LOGI(TAG,"%d", pairingData.channel);
            ESP_LOGI(TAG," in ");
            ESP_LOGI(TAG,"%d", esp_timer_get_time() -start);
            ESP_LOGI(TAG, "ms");

            addPeer(pairingData.macAddr, pairingData.channel);

            PairingStatus = PAIR_PAIRED;

        }
    }
}


static void wifi_espnow_init(void)
{
    espnow_send_sem = xSemaphoreCreateBinary();
 
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
 
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_channel(6, WIFI_SECOND_CHAN_NONE));
 
    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_register_send_cb(esp_now_send_cb));
    ESP_ERROR_CHECK(esp_now_unregister_recv_cb());
 
    esp_now_peer_info_t peer = {0};
    memcpy(peer.peer_addr, peer_mac, 6);
    peer.channel = 6;
    peer.ifidx   = WIFI_IF_STA;
    peer.encrypt = false;
    ESP_ERROR_CHECK(esp_now_add_peer(&peer));
}
 

static bool send_packet_to_hub(const leash_packet_t *pkt)
{
    xSemaphoreTake(espnow_send_sem, 0); 
    last_send_status = ESP_NOW_SEND_FAIL;
 
    esp_err_t r = esp_now_send(peer_mac, (const uint8_t *)pkt, sizeof(leash_packet_t));
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "esp_now_send fout: %s", esp_err_to_name(r));
        return false;
    }
 
    if (xSemaphoreTake(espnow_send_sem, pdMS_TO_TICKS(200)) == pdTRUE) {
        return (last_send_status == ESP_NOW_SEND_SUCCESS);
    }
    return false;
}
 

static void sensors_init(void)
{
    ESP_ERROR_CHECK(i2cdev_init());
    ESP_ERROR_CHECK(mpu6050_init_desc(&mpu_dev, MPU_ADDR, 0, I2C_SDA_PIN, I2C_SCL_PIN));
 
    while (i2c_dev_probe(&mpu_dev.i2c_dev, I2C_DEV_WRITE) != ESP_OK) {
        ESP_LOGE(TAG, "MPU6050 niet gevonden, opnieuw proberen...");
        vTaskDelay(pdMS_TO_TICKS(500));
    }
 
    ESP_ERROR_CHECK(mpu6050_init(&mpu_dev));
    
    ESP_ERROR_CHECK(mpu_write_reg(&mpu_dev.i2c_dev, 0x1C, 0x01)); 
    ESP_ERROR_CHECK(mpu_write_reg(&mpu_dev.i2c_dev, 0x1F, 20));   
    ESP_ERROR_CHECK(mpu_write_reg(&mpu_dev.i2c_dev, 0x20, 1));   
    ESP_ERROR_CHECK(mpu_write_reg(&mpu_dev.i2c_dev, 0x69, 0x15)); 
    ESP_ERROR_CHECK(mpu_write_reg(&mpu_dev.i2c_dev, 0x37, 0x20)); 
    ESP_ERROR_CHECK(mpu_write_reg(&mpu_dev.i2c_dev, 0x38, 0x40)); 
 
    
    ESP_ERROR_CHECK(hx711_init(&hx711_dev));
    hx711_power_down(&hx711_dev, false);
}
 
static bool check_and_clear_motion(void)
{
    if (gpio_get_level(WAKEUP_PIN) == 1) {
        uint8_t status = 0;
        mpu_read_reg(&mpu_dev.i2c_dev, 0x3A, &status); 
        return true;
    }
    return false;
}
 
static int32_t read_pull_grams(void)
{
    if (hx711_wait(&hx711_dev, 150) == ESP_OK) {
        int32_t raw = 0;
        if (hx711_read_average(&hx711_dev, 3, &raw) == ESP_OK) {
            int32_t grams = (int32_t)(raw / HX711_SCALE_FACTOR);
            return (grams > 0) ? grams : 0;
        }
    }
    return 0;
}
 

static void enter_deep_sleep(void)
{
    ESP_LOGI(TAG, "Terug naar deep sleep (wachten op beweging)...");
 
    
    hx711_power_down(&hx711_dev, true);
 
    
    mpu_write_reg(&mpu_dev.i2c_dev, 0x6B, 0x28);
    mpu_write_reg(&mpu_dev.i2c_dev, 0x6C, 0x47); 
 
   
    uint8_t dummy;
    mpu_read_reg(&mpu_dev.i2c_dev, 0x3A, &dummy);
    vTaskDelay(pdMS_TO_TICKS(50));
 
    
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown(
        BIT64(WAKEUP_PIN), ESP_GPIO_WAKEUP_GPIO_HIGH));
 
    esp_wifi_stop();
    esp_deep_sleep_start();
}
 

void app_main(void)
{
    //Pins instellen

    const gpio_config_t io_conf = {
        .pin_bit_mask = BIT64(WAKEUP_PIN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    gpio_config_t io_conf1 = {
    .pin_bit_mask = (1ULL << 5),      
    .mode = GPIO_MODE_OUTPUT,            
    .pull_up_en = GPIO_PULLUP_DISABLE,  
    .pull_down_en = GPIO_PULLDOWN_DISABLE,  
    .intr_type = GPIO_INTR_DISABLE             
    };
    gpio_set_level(5, 0);
    gpio_config(&io_conf);


    //Wifi en sensoren opstarten
    wifi_espnow_init();
    sensors_init();
 
    uint32_t causes = esp_sleep_get_wakeup_causes();
    if (causes & BIT(ESP_SLEEP_WAKEUP_GPIO)) {
        ESP_LOGI(TAG, "Wakker geworden door beweging aan de riem");
    } else {
        ESP_LOGI(TAG, "Eerste opstart.");
    }
 
    int64_t first_motion_sec = get_time_sec();
    int64_t last_motion_sec  = first_motion_sec;
    bool is_walking          = false;
    int32_t max_pull         = 0;
 
    while (1) {

        
        int64_t now = get_time_sec();
        bool motion = check_and_clear_motion();
 
        if (motion) {
            last_motion_sec = now;
        }
 
        int64_t active_duration = now - first_motion_sec;
        int64_t idle_duration   = now - last_motion_sec;
 
        
        if (!is_walking) {
            if (idle_duration > MAX_IDLE_DURING_CONFIRM) {
                
                ESP_LOGI(TAG, "Geen wandeling (beweging stopte na %" PRId64 "s).", active_duration);
                enter_deep_sleep();
            }
 
            if (active_duration >= WALK_CONFIRM_SEC) {
                is_walking = true;
                rtc_walk_counter++;
                ESP_LOGI(TAG, "Wandeling #%" PRIu32 " GESTART!", rtc_walk_counter);
 
                
                leash_packet_t start_pkt = {
                    .type                = PKT_TYPE_WALK_STARTED,
                    .walk_id             = rtc_walk_counter,
                    .duration_sec        = (uint32_t)active_duration,
                    .seconds_ago_started = (uint32_t)active_duration,
                   
                    
                    .is_walking          = 1
                };
                send_packet_to_hub(&start_pkt);
            }
        }
        
        else {
           
 
            leash_packet_t status_pkt = {
                .type                = PKT_TYPE_HEARTBEAT,
                .walk_id             = rtc_walk_counter,
                .duration_sec        = (uint32_t)active_duration,
                .seconds_ago_started = (uint32_t)active_duration,
                .is_walking          = 1
            };
 
           
            bool hub_in_range = send_packet_to_hub(&status_pkt);
 
            if (!hub_in_range) {
                
                ESP_LOGI(TAG, "Buiten bereik hub nog onderweg (duur: %" PRId64 "s)",
                         active_duration);
            } else {
                
                ESP_LOGI(TAG, "Hub in bereik. Stilstand: %" PRId64 "s / %ds", idle_duration, IDLE_END_AT_HOME_SEC);
 
                if (idle_duration >= IDLE_END_AT_HOME_SEC) {
                    
                    uint32_t final_duration = (uint32_t)(last_motion_sec - first_motion_sec);
                    uint32_t ago_started    = (uint32_t)(now - first_motion_sec);
 
                    leash_packet_t summary_pkt = {
                        .type                = PKT_TYPE_WALK_SUMMARY,
                        .walk_id             = rtc_walk_counter,
                        .duration_sec        = final_duration,
                        .seconds_ago_started = ago_started,
                        .is_walking          = 0
                    };
 
                   
                    for (int attempt = 0; attempt < 5; attempt++) {
                        if (send_packet_to_hub(&summary_pkt)) {
                            ESP_LOGI(TAG, "Eindverslag verzonden Duur: %" PRIu32,
                                     final_duration);
                            ESP_LOGI(TAG,"type: %d", summary_pkt.type);
                            ESP_LOGI(TAG,"walk id: %d", summary_pkt.walk_id);
                            ESP_LOGI(TAG,"tijd: %d", summary_pkt.duration_sec);
                            ESP_LOGI(TAG,"gestart: %d", summary_pkt.seconds_ago_started);
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(500));
                    }
 
                    enter_deep_sleep();
                }
            }
        }
 
        vTaskDelay(pdMS_TO_TICKS(CHECK_INTERVAL_MS));
    }
}
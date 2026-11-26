#include "clock_network.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>

static const char url[]="https://api.open-meteo.com/v1/forecast?latitude=35.68&longitude=139.76"
    "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
    "&hourly=relative_humidity_2m,wind_speed_10m&wind_speed_unit=ms&timezone=Asia%2FTokyo"
    "&timeformat=unixtime&forecast_days=7";
static EventGroupHandle_t events;
static QueueHandle_t weeks,times;
enum { ONLINE=1, LOST=2, BODY_MAX=32768 };
typedef struct { uint8_t ssid[32],password[64]; } Credentials;
static Credentials credentials;
typedef struct { char *data; size_t used; bool overflow; } Response;

static esp_err_t http_event(esp_http_client_event_t *e){
    Response *r=e->user_data;
    if(e->event_id==HTTP_EVENT_ON_DATA && e->data_len>0){
        if((size_t)e->data_len>BODY_MAX-r->used){r->overflow=true;return ESP_FAIL;}
        memcpy(r->data+r->used,e->data,e->data_len);
        r->used+=e->data_len;
    }
    return ESP_OK;
}
static bool fetch_week(WeatherWeek *week){
    Response r={.data=malloc(BODY_MAX+1)};
    if(!r.data) return false;
    esp_http_client_config_t cfg={.url=url,.crt_bundle_attach=esp_crt_bundle_attach,
        .event_handler=http_event,.user_data=&r,.timeout_ms=12000,.disable_auto_redirect=true};
    esp_http_client_handle_t http=esp_http_client_init(&cfg);
    bool ok=http && esp_http_client_perform(http)==ESP_OK &&
        esp_http_client_get_status_code(http)==200 && !r.overflow &&
        esp_http_client_is_complete_data_received(http);
    if(ok){
        r.data[r.used]=0;
        ok=parse_weather_week(r.data,r.used+1,week);
    }
    if(http) esp_http_client_cleanup(http);
    free(r.data);
    return ok;
}
static void station_event(void *ctx,esp_event_base_t base,int32_t id,void *data){
    if(base==IP_EVENT && id==IP_EVENT_STA_GOT_IP){
        xEventGroupSetBits(events,ONLINE);
    } else {
        xEventGroupClearBits(events,ONLINE);
        xEventGroupSetBits(events,LOST);
    }
}
static void sync_time(struct timeval *value){
    time_t epoch=value->tv_sec;
    xQueueOverwrite(times,&epoch);
}
static bool setup_station(void){
    if(esp_netif_init()!=ESP_OK || esp_event_loop_create_default()!=ESP_OK ||
       !esp_netif_create_default_wifi_sta() || esp_hosted_init()!=ESP_OK) return false;
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();
    while(esp_wifi_init(&init)!=ESP_OK) vTaskDelay(pdMS_TO_TICKS(60000));
    wifi_config_t cfg={0};
    memcpy(cfg.sta.ssid,credentials.ssid,sizeof(credentials.ssid));
    memcpy(cfg.sta.password,credentials.password,sizeof(credentials.password));
    if(cfg.sta.password[0]) cfg.sta.threshold.authmode=WIFI_AUTH_WPA2_PSK;
    return esp_event_handler_register(IP_EVENT,IP_EVENT_STA_GOT_IP,station_event,NULL)==ESP_OK &&
        esp_event_handler_register(IP_EVENT,IP_EVENT_STA_LOST_IP,station_event,NULL)==ESP_OK &&
        esp_event_handler_register(ESP_HOSTED_EVENT,ESP_HOSTED_EVENT_TRANSPORT_FAILURE,station_event,NULL)==ESP_OK &&
        esp_event_handler_register(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,station_event,NULL)==ESP_OK &&
        esp_wifi_set_storage(WIFI_STORAGE_RAM)==ESP_OK && esp_wifi_set_mode(WIFI_MODE_STA)==ESP_OK &&
        esp_wifi_set_config(WIFI_IF_STA,&cfg)==ESP_OK && esp_wifi_start()==ESP_OK;
}
static void network_worker(void *ignored){
    if(!setup_station()){vTaskDelete(NULL);return;}
    esp_sntp_config_t ntp=ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    ntp.sync_cb=sync_time;
    esp_netif_sntp_init(&ntp);
    unsigned backoff=5;
    WeatherWeek week;
    for(;;){
        if(!network_has_ip()){
            xEventGroupClearBits(events,LOST);
            esp_wifi_connect();
            EventBits_t bits=xEventGroupWaitBits(events,ONLINE|LOST,pdFALSE,pdFALSE,pdMS_TO_TICKS(20000));
            if(!(bits&ONLINE)){
                vTaskDelay(pdMS_TO_TICKS(backoff*1000));
                if(backoff<60) backoff=backoff>=30?60:backoff*2;
                continue;
            }
        }
        backoff=5;
        xEventGroupClearBits(events,LOST);
        bool ok=fetch_week(&week);
        if(ok) xQueueOverwrite(weeks,&week);
        xEventGroupWaitBits(events,LOST,pdTRUE,pdFALSE,pdMS_TO_TICKS(ok?3600000:300000));
    }
}
void network_start(nvs_handle_t storage){
    size_t n=sizeof(credentials);
    if(nvs_get_blob(storage,"wifi_sta",&credentials,&n)!=ESP_OK || n!=sizeof(credentials) ||
       !credentials.ssid[0]) return;
    events=xEventGroupCreate();
    weeks=xQueueCreate(1,sizeof(WeatherWeek));
    times=xQueueCreate(1,sizeof(time_t));
    if(events && weeks && times) xTaskCreate(network_worker,"weather_wifi",12288,NULL,4,NULL);
}
bool network_has_ip(void){return events && (xEventGroupGetBits(events)&ONLINE);}
bool network_take_week(WeatherWeek *result){return weeks && xQueueReceive(weeks,result,0)==pdTRUE;}
time_t network_take_time(void){
    time_t epoch=0;
    if(times) xQueueReceive(times,&epoch,0);
    return epoch;
}
static bool decode(const char *hex,size_t n,uint8_t *out,size_t cap){
    if(n%2 || n>2*cap || strspn(hex,"0123456789abcdef")<n) return false;
    for(size_t i=0;i<n;i+=2){
        char pair[3]={hex[i],hex[i+1],0};
        out[i/2]=strtoul(pair,NULL,16);
        if(!out[i/2]) return false;
    }
    return true;
}
bool network_configure(nvs_handle_t storage,const char *line){
    esp_err_t err;
    if(!strcmp(line,"NET OFF")){
        err=nvs_erase_key(storage,"wifi_sta");
        if(err==ESP_ERR_NVS_NOT_FOUND) return true;
    } else {
        if(strncmp(line,"NET SET ",8)) return false;
        const char *ssid=line+8,*sep=strchr(ssid,' ');
        Credentials cfg={0};
        if(!sep || sep==ssid || !decode(ssid,sep-ssid,cfg.ssid,sizeof(cfg.ssid)) ||
           !decode(sep+1,strlen(sep+1),cfg.password,sizeof(cfg.password))) return false;
        err=nvs_set_blob(storage,"wifi_sta",&cfg,sizeof(cfg));
    }
    return err==ESP_OK && nvs_commit(storage)==ESP_OK;
}

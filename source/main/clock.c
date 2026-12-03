#include <fcntl.h>
#include <sys/time.h>
#include "esp_system.h"
#include "clock_network.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <unistd.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include <math.h>
#include <stdio.h>
#include <time.h>
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "driver/i2c_master.h"
#include "esp_cache.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_lcd_st7121.h"
#include "esp_lcd_st7123.h"
#include "panel_tables.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "glyphs.h"
#include "motto.h"
#ifndef CLOCK_LANDSCAPE
#define CLOCK_LANDSCAPE 0
#endif

// The portrait layout stacks today's conditions, clock, and weekly outlook.
enum {
    today_y_offset = CLOCK_LANDSCAPE ? 0 : -166,
    forecast_x_offset = CLOCK_LANDSCAPE ? 0 : -640,
    forecast_y_offset = CLOCK_LANDSCAPE ? 0 : 550,
    forecast_extra_width = CLOCK_LANDSCAPE ? 0 : 60
};

#define CHECK ESP_ERROR_CHECK
#define COUNT(a) (sizeof(a)/sizeof(a[0]))
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t rtc;
static uint16_t *frame;
static uint16_t *scanout;


static i2c_master_dev_handle_t device(int address){
    i2c_device_config_t config={.device_address=address,.scl_speed_hz=100000};
    i2c_master_dev_handle_t dev;
    CHECK(i2c_master_bus_add_device(bus,&config,&dev));
    return dev;
}
static void regwrite(i2c_master_dev_handle_t dev,int reg,int value){
    uint8_t bytes[]={reg,value};
    CHECK(i2c_master_transmit(dev,bytes,2,200));
}
static void setup_display(void){
    i2c_master_bus_config_t config={.sda_io_num=31,.scl_io_num=32,.clk_source=I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt=7,.flags.enable_internal_pullup=true};
    CHECK(i2c_new_master_bus(&config,&bus));
    i2c_master_dev_handle_t exp=device(0x43);
    uint8_t regs[]={5,3,7},values[3];
    for(int i=0;i<3;i++) CHECK(i2c_master_transmit_receive(exp,&regs[i],1,values+i,1,200));
    regwrite(exp,5,values[0]&~0x30);
    regwrite(exp,3,values[1]|0x30);
    regwrite(exp,7,values[2]&~0x30);
    vTaskDelay(pdMS_TO_TICKS(100));
    regwrite(exp,5,values[0]|0x30);
    vTaskDelay(pdMS_TO_TICKS(150));
    bool st=i2c_master_probe(bus,0x55,200)==ESP_OK;
    uint8_t version=3;
    if(st){
        uint8_t addr[]={0,0};
        i2c_master_transmit_receive(device(0x55),addr,2,&version,1,200);
    }
    esp_ldo_channel_handle_t ldo;
    esp_ldo_channel_config_t power={.chan_id=3,.voltage_mv=2500};
    CHECK(esp_ldo_acquire_channel(&power,&ldo));
    esp_lcd_dsi_bus_handle_t dsi;
    esp_lcd_dsi_bus_config_t lanes={.num_data_lanes=2,.lane_bit_rate_mbps=st?965:900};
    CHECK(esp_lcd_new_dsi_bus(&lanes,&dsi));
    esp_lcd_panel_io_handle_t io;
    esp_lcd_dbi_io_config_t dbi={.lcd_cmd_bits=8,.lcd_param_bits=8};
    CHECK(esp_lcd_new_panel_io_dbi(dsi,&dbi,&io));
    esp_lcd_dpi_panel_config_t dpi={.dpi_clock_freq_mhz=st?70:60,.num_fbs=1,
        .in_color_format=LCD_COLOR_FMT_RGB565,.out_color_format=LCD_COLOR_FMT_RGB565,
        .video_timing={.h_size=720,.v_size=1280,.hsync_pulse_width=st?2:40,
        .hsync_back_porch=st?40:140,.hsync_front_porch=40,.vsync_pulse_width=st?(version==1?20:2):4,
        .vsync_back_porch=st?(version==1?24:8):20,.vsync_front_porch=st?(version==1?200:220):20}};
    esp_lcd_panel_handle_t panel;
    esp_lcd_panel_dev_config_t cfg={.reset_gpio_num=-1,.bits_per_pixel=24};
    if(st && version==1){
        st7121_vendor_config_t vendor={.mipi_config={.dsi_bus=dsi,.dpi_config=&dpi}};
        cfg.vendor_config=&vendor;
        CHECK(esp_lcd_new_panel_st7121(io,&cfg,&panel));
    } else if(st){
        st7123_vendor_config_t vendor={.mipi_config={.dsi_bus=dsi,.dpi_config=&dpi,.lane_num=2},
            .init_cmds=st7123_vendor_specific_init_default,.init_cmds_size=COUNT(st7123_vendor_specific_init_default)};
        cfg.vendor_config=&vendor;
        CHECK(esp_lcd_new_panel_st7123(io,&cfg,&panel));
    } else {
        CHECK(esp_lcd_new_panel_dpi(dsi,&dpi,&panel));
        for(int i=0;i<COUNT(tab5_lcd_ili9881c_specific_init_code_default);i++){
            const st7123_lcd_init_cmd_t *cmd=&tab5_lcd_ili9881c_specific_init_code_default[i];
            CHECK(esp_lcd_panel_io_tx_param(io,cmd->cmd,cmd->data,cmd->data_bytes));
        }
        CHECK(esp_lcd_panel_io_tx_param(io,0x11,NULL,0));
        vTaskDelay(pdMS_TO_TICKS(120));
        CHECK(esp_lcd_panel_io_tx_param(io,0x29,NULL,0));
    }
    if(st) CHECK(esp_lcd_panel_reset(panel));
    CHECK(esp_lcd_panel_init(panel));
    if(st) CHECK(esp_lcd_panel_disp_on_off(panel,true));
    CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel,1,(void**)&scanout));
    frame=heap_caps_malloc(1280*720*2,MALLOC_CAP_SPIRAM);
    assert(frame);
    rtc=device(0x32);
}

static void rect(int x,int y,int width,int height,uint16_t color){
    for(int i=x;i<x+width;i++)
        for(int j=y;j<y+height;j++)
            if(CLOCK_LANDSCAPE){
                if((unsigned)i<1280 && (unsigned)j<720) frame[i*720+719-j]=color;
            } else if((unsigned)i<720 && (unsigned)j<1280){
                frame[j*720+i]=color;
            }
}
static void label(int x,int y,const char *s,const Glyph *font,uint16_t color){
    while(*s){
        const Glyph *g=&font[(unsigned char)*s++-32];
        for(int row=0;row<g->h;row++)
            for(int col=0;col<g->w;col++)
                if(g->bits[row*((g->w+7)/8)+col/8] & (128>>(col%8)))
                    rect(x+col+g->left,y+row+g->top,1,1,color);
        x+=g->advance;
    }
}

static int bcd(int n){return (n>>4)*10+(n&15);}
static int enc(int n){return (n/10)*16+n%10;}
static bool read_time(struct tm *t){
    uint8_t reg=0x10,r[7];
    if(i2c_master_transmit_receive(rtc,&reg,1,r,7,100)!=ESP_OK) return false;
    *t=(struct tm){.tm_sec=bcd(r[0]&127),.tm_min=bcd(r[1]&127),.tm_hour=bcd(r[2]&63),
        .tm_mday=bcd(r[4]&63),.tm_mon=bcd(r[5]&31)-1,.tm_year=100+bcd(r[6])};
    if(t->tm_mon<0||t->tm_mon>11||t->tm_mday<1||t->tm_mday>31||t->tm_hour>23||t->tm_min>59||t->tm_sec>59) return false;
    time_t japan=mktime(t)+9*3600;
    return gmtime_r(&japan,t)!=NULL;
}

static bool write_rtc(time_t epoch){
    struct tm utc;
    gmtime_r(&epoch,&utc);
    uint8_t data[]={0x10,enc(utc.tm_sec),enc(utc.tm_min),enc(utc.tm_hour),1<<utc.tm_wday,
        enc(utc.tm_mday),enc(utc.tm_mon+1),enc(utc.tm_year-100)};
    return i2c_master_transmit(rtc,data,sizeof(data),200)==ESP_OK;
}
static const uint16_t charcoal=0x18e3, white=0xf79e, muted=0x9cf3, rule=0x3186, cyan=0x2e9f;
static WeatherWeek cache;
#define outlook cache.daily
#define hourly cache.hours

static bool wifi_power_on(void){
    i2c_device_config_t cfg={.device_address=0x44,.scl_speed_hz=100000};
    i2c_master_dev_handle_t exp;
    if(i2c_master_bus_add_device(bus,&cfg,&exp)!=ESP_OK) return false;
    // PI4IOE2 P0 supplies WLAN power. Preserve other port states.
    const uint8_t regs[]={5,3,7};
    bool ok=true;
    for(int i=0;i<3 && ok;i++){
        uint8_t val,data[2]={regs[i],0};
        ok=i2c_master_transmit_receive(exp,regs+i,1,&val,1,200)==ESP_OK;
        if(ok){
            data[1]=regs[i]==7?(val&~1):(val|1);
            ok=i2c_master_transmit(exp,data,2,200)==ESP_OK;
        }
    }
    i2c_master_bus_rm_device(exp);
    return ok;
}
static void disc(int x,int y,int r,uint16_t color){
    for(int dy=-r;dy<=r;dy++){
        int dx=(int)sqrt(r*r-dy*dy);
        rect(x-dx,y+dy,2*dx+1,1,color);
    }
}
static const char *condition(int code){
    if(code<=1) return "Clear";
    if(code==2) return "Partly cloudy";
    if(code==3) return "Overcast";
    if(code<=48) return "Fog";
    if(code<=57) return "Drizzle";
    if((code>=71 && code<=77)||code==85||code==86) return "Snow";
    if(code>=95) return "Thunder";
    return "Rain";
}
static void weather_icon(int x,int y,int code,int scale){
    if(code<3) disc(x+4*scale,y-4*scale,6*scale,0xff07);
    if(code>=2){
        disc(x-5*scale,y+scale,5*scale,white);
        disc(x,y-2*scale,6*scale,white);
        disc(x+6*scale,y+scale,4*scale,white);
        rect(x-5*scale,y,12*scale,5*scale,white);
        if(code>=51) for(int i=-1;i<2;i++) disc(x+i*4*scale,y+9*scale,scale,cyan);
    }
}
// Align the visible icon with the glyph bounds, including descenders.
static void weather_label(int icon_x,int text_x,int text_y,int code,int scale,const Glyph *font){
    const char *name=condition(code);
    int top=1000,bottom=0;
    for(const char *ch=name;*ch;ch++){
        const Glyph *g=&font[(unsigned char)*ch-32];
        if(!g->h) continue;
        if(g->top<top) top=g->top;
        if(g->top+g->h-1>bottom) bottom=g->top+g->h-1;
    }
    // A negative anchor centers the visible glyphs on that screen row.
    if(text_y<0) text_y=-text_y-(top+bottom+1)/2;
    int icon_top=(code<3?-10:-8)*scale;
    int icon_bottom=(code<2?2:code>=51?10:6)*scale;
    int origin=text_y+(top+bottom-icon_top-icon_bottom+1)/2;
    weather_icon(icon_x,origin,code,scale);
    label(text_x,text_y,name,font,white);
}
static int text_width(const char *text,const Glyph *font){
    int width=0;
    while(*text) width+=font[(unsigned char)*text++-32].advance;
    return width;
}
static void temperature_arrow(int x,int y,int direction){
    rect(x,y-5,2,11,muted);
    for(int i=0;i<5;i++){
        int row=y+direction*(5-i);
        rect(x-i,row,2,1,muted);
        rect(x+i,row,2,1,muted);
    }
}
static void weather_metrics(const Forecast *forecast,int hour){
    const Hourly *data=&hourly[forecast->day%7];
    bool valid=data->day==forecast->day;
    int x=152+text_width(condition(forecast->code),small)+18;
    char value[24];
    for(int i=0;i<2;i++){
        temperature_arrow(x,371+today_y_offset,i==0?-1:1);
        snprintf(value,sizeof(value),"%d",i==0?forecast->high:forecast->low);
        label(x+12,360+today_y_offset,value,tiny,white);
        x+=12+text_width(value,tiny);
        disc(x+3,368+today_y_offset,2,white);
        x+=18;
    }
    for(int i=0;i<6;i++) rect(x+5-i/2,365+today_y_offset+i,1+2*(i/2),1,muted);
    disc(x+5,373+today_y_offset,4,muted);
    if(valid && data->humidity[hour]<=100) snprintf(value,sizeof(value),"%u%%",data->humidity[hour]);
    else snprintf(value,sizeof(value),"--%%");
    label(x+18,360+today_y_offset,value,tiny,white);
    x+=18+text_width(value,tiny)+14;
    rect(x+2,366+today_y_offset,9,2,muted); rect(x,371+today_y_offset,15,2,muted); rect(x+4,376+today_y_offset,8,2,muted);
    if(valid && data->wind_tenths[hour]!=65535){
        unsigned wind=data->wind_tenths[hour];
        snprintf(value,sizeof(value),"%u.%u m/s",wind/10,wind%10);
    } else snprintf(value,sizeof(value),"-- m/s");
    label(x+20,360+today_y_offset,value,tiny,white);
}
// Scanline spans of a navigation arrow pointing northeast, in a 28 px box.
static void location_arrow(int x,int y){
    static const uint8_t spans[][2]={
        {0,0}, {26,1}, {24,3}, {21,5}, {19,7}, {16,9}, {14,11},
        {11,14}, {9,15}, {6,18}, {4,19}, {1,22}, {4,19}, {7,15},
        {9,13}, {12,9}, {12,9}, {13,8}, {13,7}, {13,7}, {14,5},
        {14,5}, {15,4}, {15,3}, {15,3}, {16,1}, {16,1}, {0,0}
    };
    for(int row=0;row<28;row++)
        rect(x+spans[row][0],y+row,spans[row][1],1,cyan);
}
static void wifi_icon(int x,int y,bool online){
    uint16_t color=online?cyan:muted;
    for(int dy=1;dy<=22;dy++){
        for(int dx=-dy;dx<=dy;dx++){
            int r2=dx*dx+dy*dy;
            if((r2>=19*19 && r2<=22*22) ||
               (r2>=13*13 && r2<=16*16) ||
               (r2>=7*7 && r2<=10*10))
                rect(x+dx,y-dy,1,1,color);
        }
    }
    disc(x,y,2,color);
}
enum { footer_size = 48 };

static esp_err_t commit_forecast(nvs_handle_t storage, char *footer){
    struct tm updated;
    char next[footer_size] = {0};
    if(read_time(&updated))
        strftime(next,sizeof(next),"Open-Meteo   Last Update: %m/%d %H:%M",&updated);
    esp_err_t err=nvs_set_blob(storage,"wx_footer",next,strlen(next)+1);
    if(err==ESP_OK) err=nvs_commit(storage);
    if(err==ESP_OK) strcpy(footer,next);
    return err;
}

static const char install_footer[]="Open-Meteo   Last Update: --/-- --:--";

static void render(const struct tm *t,const char *footer,bool online){
    for(int i=0;i<1280*720;i++) frame[i]=charcoal;
    // A location arrow and compact heading leave the center of the face open.
    location_arrow(70,36);
    label(108,32,"TOKYO",small,white);
    wifi_icon(CLOCK_LANDSCAPE?1220:660,62,online);
    label(704+forecast_x_offset,119+forecast_y_offset,"7-day forecast",small,white);
    label(1058+forecast_x_offset,134+forecast_y_offset,"HI / LO",tiny,muted);
    label(1178+forecast_x_offset,134+forecast_y_offset,"RAIN",tiny,muted);
    if(t){
        struct tm local=*t;
        int today=(int)(mktime(&local)/86400);
        char buf[64];
        const Forecast *current=&outlook[today%7];
        if(current->day==today){
            weather_label(98,152,-(371+today_y_offset),current->code,3,small);
            weather_metrics(current,t->tm_hour);
        }
        strftime(buf,sizeof(buf),"%H:%M",t);
        label(64,380+today_y_offset,buf,big,white);
        strftime(buf,sizeof(buf),"%A, %d %B",t);
        label(78,621+today_y_offset,buf,small,white);
        for(int i=0;i<7;i++){
            int day=today+i, y=188+forecast_y_offset+i*66;
            const Forecast *f=&outlook[day%7];
            time_t date=(time_t)day*86400;
            struct tm d; gmtime_r(&date,&d);
            rect(704+forecast_x_offset,y-12,532+forecast_extra_width,1,rule);
            strftime(buf,sizeof(buf),"%d",&d);
            uint16_t date_color=white;
            if(d.tm_wday==0) date_color=0xfa6d;
            if(d.tm_wday==6) date_color=0x54df;
            label(704+forecast_x_offset,y,buf,small,date_color);
            strftime(buf,sizeof(buf),"%a",&d);
            label(761+forecast_x_offset,y+8,buf,tiny,muted);
            if(f->day==day){
                weather_label(838+forecast_x_offset,866+forecast_x_offset,y+6,f->code,1,body);
                snprintf(buf,sizeof(buf),"%d / %d",f->high,f->low);
                label(1058+forecast_x_offset,y+6,buf,body,white);
                snprintf(buf,sizeof(buf),"%d%%",f->rain);
                label(1178+forecast_x_offset,y+6,buf,body,white);
            } else label(866+forecast_x_offset,y+6,"Awaiting update",body,muted);
        }
    } else label(64,380+today_y_offset,"--:--",big,white);
    label(704+forecast_x_offset,665+forecast_y_offset,footer[0]?footer:install_footer,tiny,muted);
    int motto_x=CLOCK_LANDSCAPE?1040:460, motto_y=CLOCK_LANDSCAPE?658:1208;
    for(int y=0;y<32;y++)
        for(int x=0;x<196;x++) rect(motto_x+x,motto_y+y,1,1,motto[y][x]);
    memcpy(scanout,frame,1280*720*2);
    esp_cache_msync(scanout,1280*720*2,ESP_CACHE_MSYNC_FLAG_DIR_C2M);
}
static const volatile struct {
    char marker[16] __attribute__((nonstring));
    uint32_t fetched_at;
    WeatherWeek week;
} install_seed = { .marker="Tab5WeatherSeed1" };

static bool import_install_week(nvs_handle_t storage, const char *install_footer){
    uint32_t recorded=0, incoming=install_seed.fetched_at;
    size_t length=sizeof(recorded);
    if(!incoming || (nvs_get_blob(storage,"seed_id",&recorded,&length)==ESP_OK &&
                     length==sizeof(recorded) && recorded==incoming)) return false;
    if(nvs_set_blob(storage,"week_v1",&cache,sizeof(cache))==ESP_OK &&
       nvs_set_blob(storage,"wx_footer",install_footer,strlen(install_footer)+1)==ESP_OK &&
       nvs_set_blob(storage,"seed_id",&incoming,sizeof(incoming))==ESP_OK)
        return nvs_commit(storage)==ESP_OK;
    return false;
}

void app_main(void){
    if(!usb_serial_jtag_is_driver_installed()){
        usb_serial_jtag_driver_config_t usb=USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        usb.rx_buffer_size=2048;
        CHECK(usb_serial_jtag_driver_install(&usb));
    }
    usb_serial_jtag_vfs_use_driver();
    setup_display();
    cache=install_seed.week;
    nvs_handle_t storage;
    bool saved=nvs_flash_init()==ESP_OK && nvs_open("clock",NVS_READWRITE,&storage)==ESP_OK;
    char footer[footer_size]={0};
    size_t bytes=sizeof(outlook);
    bool fresh_install=saved && import_install_week(storage,install_footer);
    if(saved){
        size_t footer_bytes=sizeof(footer);
        if(nvs_get_blob(storage,"wx_footer",footer,&footer_bytes)!=ESP_OK) footer[0]=0;
        footer[sizeof(footer)-1]=0;
        if(strncmp(footer,"Open-Meteo    Last Update ",26)==0){
            memmove(footer+13,footer+14,11);
            footer[24]=':';
        }
        size_t full=sizeof(cache);
        if(nvs_get_blob(storage,"week_v1",&cache,&full)!=ESP_OK || full!=sizeof(cache)){
            nvs_get_blob(storage,"forecast",outlook,&bytes);
            bytes=sizeof(hourly);
            nvs_get_blob(storage,"hourly",hourly,&bytes);
        }
    }
    fcntl(STDIN_FILENO,F_SETFL,fcntl(STDIN_FILENO,F_GETFL)|O_NONBLOCK);
    setvbuf(stdin,NULL,_IONBF,0);
    setenv("TZ","UTC0",1); tzset();
    gpio_set_direction(22,GPIO_MODE_OUTPUT);
    bool system_synced=false;
    struct tm boot;
    time_t epoch=read_time(&boot)?mktime(&boot)-9*3600:0;
    time_t installed_at=install_seed.fetched_at;
    // Use the PC timestamp once; replaying it on later boots would rewind the clock.
    if(fresh_install && installed_at>=1704067200 && installed_at<4102444800LL && epoch<installed_at){
        epoch=installed_at;
        write_rtc(epoch);
    }
    if(epoch>=1704067200 && epoch<4102444800LL){
        struct timeval tv={.tv_sec=epoch};
        system_synced=settimeofday(&tv,NULL)==0;
    }
    size_t config_size=0;
    if(saved && nvs_get_blob(storage,"wifi_sta",NULL,&config_size)==ESP_OK && wifi_power_on())
        network_start(storage);
    bool display_dirty=true, last_online=false, clock_valid=false;
    time_t last_minute=-1, minute=-1;
    TickType_t last_read=xTaskGetTickCount()-pdMS_TO_TICKS(1000);
    struct tm t={0};
    int used=0;
    char input[256];
    static WeatherWeek downloaded;
    for(;;){
        if(saved && network_take_week(&downloaded)){
            if(nvs_set_blob(storage,"week_v1",&downloaded,sizeof(downloaded))==ESP_OK &&
               commit_forecast(storage,footer)==ESP_OK){cache=downloaded;display_dirty=true;}
        }
        time_t ntp=network_take_time();
        if(ntp>=1704067200 && ntp<4102444800LL){
            system_synced=true; // SNTP has already set the system clock.
            write_rtc(ntp);
        }
        int c;
        while((c=getchar())!=EOF){
            if(c=='\n'||c=='\r'){
                input[used]=0;
                if(!strncmp(input,"NET ",4)){
                    bool ok=saved && network_configure(storage,input);
                    memset(input,0,sizeof(input));
                    puts(ok?"NET SAVED":"NET ERROR"); fflush(stdout);
                    if(ok){vTaskDelay(pdMS_TO_TICKS(450));esp_restart();}
                }
                long long epoch=strncmp(input,"SYNC ",5)==0 ? strtoll(input+5,NULL,10) : 0;
                if(epoch>=1704067200 && epoch<4102444800LL){
                    struct timeval tv={.tv_sec=epoch};
                    if(settimeofday(&tv,NULL)==0){
                        system_synced=true;
                        puts(write_rtc(epoch)?"CLOCK SYNCED":"CLOCK VOLATILE");
                    } else puts("CLOCK ERROR");
                    fflush(stdout);
                }
                int day,offset;
                if(sscanf(input,"WH %d %n",&day,&offset)==1 && day>=19723 && day<47482){
                    const char *hex=input+offset;
                    if(strlen(hex)==144 && strspn(hex,"0123456789abcdef")==144){
                        Hourly record={.day=day};
                        for(int h=0;h<24;h++){
                            unsigned rh,wind;
                            sscanf(hex+6*h,"%2x%4x",&rh,&wind);
                            record.humidity[h]=rh;
                            record.wind_tenths[h]=wind;
                        }
                        hourly[day%7]=record;
                        display_dirty=true;
                        if(saved && nvs_set_blob(storage,"week_v1",&cache,sizeof(cache))==ESP_OK
                            && commit_forecast(storage,footer)==ESP_OK) printf("WH OK %d\n",day);
                    }
                }
                Forecast f;
                if(sscanf(input,"WX %d %d %d %d %d",&f.day,&f.code,&f.high,&f.low,&f.rain)==5
                    && f.day>=19723 && f.day<47482 && f.code>=0 && f.code<=99
                    && f.low>=-100 && f.high<=100 && f.high>=f.low && f.rain>=0 && f.rain<=100){
                    outlook[f.day%7]=f;
                    display_dirty=true;
                    if(saved && nvs_set_blob(storage,"week_v1",&cache,sizeof(cache))==ESP_OK
                        && commit_forecast(storage,footer)==ESP_OK) printf("WX OK %d\n",f.day);
                }
                used=0;
            } else if(used<sizeof(input)-1) input[used++]=c;
        }
        clearerr(stdin);
        TickType_t now=xTaskGetTickCount();
        if((TickType_t)(now-last_read)>=pdMS_TO_TICKS(1000)){
            last_read=now;
            if(system_synced){
                time_t japan=time(NULL)+9*3600;
                clock_valid=gmtime_r(&japan,&t)!=NULL;
            } else {
                clock_valid=read_time(&t);
                if(clock_valid){
                    struct timeval tv={.tv_sec=mktime(&t)-9*3600};
                    clock_valid=tv.tv_sec>=1704067200 && tv.tv_sec<4102444800LL;
                    if(clock_valid) system_synced=settimeofday(&tv,NULL)==0;
                }
            }
            minute=clock_valid?mktime(&t)/60:-1;
        }
        bool online=network_has_ip();
        if(display_dirty || minute!=last_minute || online!=last_online){
            render(clock_valid?&t:NULL,footer,online);
            gpio_set_level(22,1);
            last_minute=minute;
            last_online=online;
            display_dirty=false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

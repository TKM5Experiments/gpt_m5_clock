#include "weather_data.h"
#include "cJSON.h"
#include <math.h>

static bool values(const cJSON *object,const char **names,cJSON **cursor,int count,int length){
    for(int i=0;i<count;i++){
        cJSON *array=cJSON_GetObjectItemCaseSensitive(object,names[i]);
        if(!cJSON_IsArray(array)||cJSON_GetArraySize(array)!=length) return false;
        cursor[i]=array->child;
    }
    return true;
}
static bool in_range(const cJSON *item,double low,double high){
    return cJSON_IsNumber(item) && item->valuedouble>=low && item->valuedouble<=high;
}
bool parse_weather_week(const char *json,size_t length,WeatherWeek *week){
    const char *dn[]={"time","weather_code","temperature_2m_max","temperature_2m_min","precipitation_probability_max"};
    const char *hn[]={"time","relative_humidity_2m","wind_speed_10m"};
    cJSON *root=cJSON_ParseWithLength(json,length),*d[5],*h[3];
    bool ok=values(cJSON_GetObjectItem(root,"daily"),dn,d,5,7)
         && values(cJSON_GetObjectItem(root,"hourly"),hn,h,3,168);
    int first=0;
    for(int i=0;ok && i<7;i++){
        if(!in_range(d[0],1704034800.,4102412400.) || !in_range(d[1],0,99)
            || !in_range(d[2],-100,100) || !in_range(d[3],-100,d[2]->valuedouble)
            || !in_range(d[4],0,100)){ok=false;break;}
        int64_t midnight=(int64_t)d[0]->valuedouble;
        int day=(midnight+32400)/86400;
        if(!i) first=day;
        if(day!=first+i || (midnight+32400)%86400){ok=false;break;}
        int slot=day%7;
        week->daily[slot]=(Forecast){day,d[1]->valueint,lround(d[2]->valuedouble),
            lround(d[3]->valuedouble),lround(d[4]->valuedouble)};
        Hourly *hours=&week->hours[slot];
        hours->day=day;
        for(int j=0;j<24;j++){
            if(!cJSON_IsNumber(h[0]) || h[0]->valuedouble!=midnight+j*3600 ||
               !(cJSON_IsNull(h[1]) || in_range(h[1],0,100)) ||
               !(cJSON_IsNull(h[2]) || in_range(h[2],0,6553))){ok=false;break;}
            hours->humidity[j]=cJSON_IsNull(h[1])?255:lround(h[1]->valuedouble);
            hours->wind_tenths[j]=cJSON_IsNull(h[2])?65535:lround(h[2]->valuedouble*10);
            for(int k=0;k<3;k++) h[k]=h[k]->next;
        }
        for(int k=0;k<5;k++) d[k]=d[k]->next;
    }
    cJSON_Delete(root);
    return ok;
}

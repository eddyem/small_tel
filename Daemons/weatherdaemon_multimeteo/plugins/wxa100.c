/*
 * This file is part of the weatherdaemon project.
 * Copyright 2026 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <math.h>
#include <string.h>

#include "weathlib.h"

#define SENSOR_NAME  "WXA100-06 ultrasonic meteostation"

// static const char *emultemplate = "0R0,S=1.9,D=217.2,P=787.7,T=10.8,H=69.0,R=31.0,Ri=0.0,Rs=Y";

enum{
    NWIND,      // speed in m/s
    NWINDDIR,   // direction from north
    NHUMIDITY,  // humidity in percents
    NAMB_TEMP,  // outern temperature in degC
    NPRESSURE,  // pressure in hPa
    NPRECIP,    // ==1 if it's raining
    NPRECIPLVL, // cumulative rain level (mm)
    NPRECIPINT, // rain rate, mm/h
    NAMOUNT
};

static const val_t values[NAMOUNT] = {
    [NWIND]     = {.sense = VAL_OBLIGATORY, .type = VALT_FLOAT, .meaning = IS_WIND},
    [NWINDDIR]  = {.sense = VAL_OBLIGATORY,.type = VALT_FLOAT, .meaning = IS_WINDDIR},
    [NHUMIDITY] = {.sense = VAL_OBLIGATORY, .type = VALT_FLOAT, .meaning = IS_HUMIDITY},
    [NAMB_TEMP] = {.sense = VAL_OBLIGATORY, .type = VALT_FLOAT, .meaning = IS_AMB_TEMP},
    [NPRESSURE] = {.sense = VAL_OBLIGATORY, .type = VALT_FLOAT, .meaning = IS_PRESSURE},
    [NPRECIP]   = {.sense = VAL_BROKEN, .type = VALT_UINT, .meaning = IS_PRECIP}, // this sensor lies
    [NPRECIPLVL]= {.sense = VAL_BROKEN,.type = VALT_FLOAT, .meaning = IS_PRECIP_LEVEL},
    [NPRECIPINT]= {.sense = VAL_BROKEN,.type = VALT_FLOAT, .meaning = IS_OTHER, .name = "PRECRATE", .comment = "Precipitation rate, mm/h"},
};

typedef struct{
    const char *parname;    // parameter started value
    int isboolean;          // ==1 if answer Y/N
    int parlen;             // parameter length in bytes
    int index;              // index in data array
} wpair_t;

//static weather_t lastweather;

static const wpair_t wpairs[] = {
    {"S=", 0, 2, NWIND},
    {"D=", 0, 2, NWINDDIR},
    {"P=", 0, 2, NPRESSURE},
    {"T=", 0, 2, NAMB_TEMP},
    {"H=", 0, 2, NHUMIDITY},
    {"R=", 0, 2, NPRECIPLVL},
    {"Ri=",0, 3, NPRECIPINT},
    {"Rs=",1, 3, NPRECIP},
    {NULL, 0, 0, 0}
};

static int parseans(sensordata_t *sensor, char *str){
    int ncollected = 0;
    if(!sensor || !sensor->privdata) return 0;
    if(strncmp(str, "0R0,", 4)){
        WARNX("Wrong answer");
        LOGWARN("poll_device() get wrong answer: %s", str);
        return 0;
    }

    // init with NaNs
    double *lastweather = (double*) sensor->privdata;
    for(int i = 0; i < NAMOUNT; ++i) lastweather[i] = NAN;

    char *token = strtok(str, ",");
    while(token){
        const wpair_t *el = wpairs;
        while(el->parname){
            if(strncmp(token, el->parname, el->parlen) == 0){ // found next parameter
                token += el->parlen;
                char *endptr;
                if(el->isboolean){
                    lastweather[el->index] = (*token == 'Y') ? 1. : 0.;
                    ++ncollected;
                }else{
                    lastweather[el->index] = strtod(token, &endptr);
                    if(endptr != token){
                        ++ncollected; // good double
                        if(NPRESSURE == el->index) lastweather[el->index] *= 0.7500616; // hPa to mmHg
                    }
                }
                break;
            }
            ++el;
        }
        token = strtok(NULL, ",");
    }
  //  DBG("Got %d values", ncollected);
    return ncollected;
}

static void *mainthread(void *s){
    FNAME();
    char buf[BUFSIZ];
    time_t tpoll = 0;
    sensordata_t *sensor = (sensordata_t *)s;
    if(!sensor || sensor->fdes < 0) goto thr_exit;
    // clear bad data
    while(sl_canread(sensor->fdes)){
        if(read(sensor->fdes, buf, BUFSIZ) <= 0) goto thr_exit;
    }

    while(sensor->fdes > -1 && sensor->privdata){
        time_t tnow = time(NULL);
        if(tnow - tpoll >= sensor->tpoll){
            if(6 != write(sensor->fdes, "!0R0\r\n", 6)){
                WARN("Can't ask new data");
                break;
            }
//            DBG("poll @%zd, pollt=%zd", tnow, sensor->tpoll);
            tpoll = tnow;
        }
        int canread = sl_canread(sensor->fdes);
        if(canread < 0){
            WARNX("Disconnected fd %d", sensor->fdes);
            break;
        }else if(canread == 1){
            ssize_t got = read(sensor->fdes, buf, BUFSIZ);
            if(got > 0){
                sl_RB_write(sensor->ringbuffer, (uint8_t*)buf, got);
            }else if(got <= 0){
                DBG("Disconnected?");
                break;
            }
        }
        if(sl_RB_datalen(sensor->ringbuffer) > BUFSIZ-1){
            WARNX("Overfull? Clear data from ring buffer");
            sl_RB_clearbuf(sensor->ringbuffer);
        }
        double *lastweather = (double*)sensor->privdata;
        if(sl_RB_readline(sensor->ringbuffer, buf, BUFSIZ-1) > 0 && parseans(sensor, buf) > 0){
            tnow = time(NULL);
            pthread_mutex_lock(&sensor->valmutex);
            for(int idx = 0; idx < NAMOUNT; ++idx){
                if(idx == NPRECIP) continue;
                if(!isnan(lastweather[idx])){
                    sensor->values[idx].value.f = (float) lastweather[idx];
                    sensor->values[idx].time = tnow;
                }
            }
            if(!isnan(lastweather[NPRECIP])){
                sensor->values[NPRECIP].value.u = (lastweather[NPRECIP] > 0.) ? 1 : 0;
                sensor->values[NPRECIP].time = tnow;
            }
            pthread_mutex_unlock(&sensor->valmutex);
            if(sensor->freshdatahandler) sensor->freshdatahandler(sensor);
        }
    }
thr_exit:
    if(sensor){
        if(sensor->fdes > -1){
            close(sensor->fdes);
            sensor->fdes = -1;
        }
        sensor->thread = 0;
    }
    return NULL;
}

int sensor_init(sensordata_t *s){
    FNAME();
    if(!s) return FALSE;
    int fd = getFD(s->path);
    if(fd < 0) return FALSE;
    s->privdata = MALLOC(double, NAMOUNT); // private array for parser
    if(!s->privdata) return FALSE;
    snprintf(s->name, NAME_LEN, "%s", SENSOR_NAME);
    s->fdes = fd;
    s->values = MALLOC(val_t, NAMOUNT);
    for(int i = 0; i < NAMOUNT; ++i) s->values[i] = values[i];
    s->Nvalues = NAMOUNT;
    if(!(s->ringbuffer = sl_RB_new(BUFSIZ)) ||
        pthread_create(&s->thread, NULL, mainthread,  (void*)s)){
        FREE(s->privdata);
        return FALSE;
    }
    return TRUE;
}


/*
 * This file is part of the weatherdaemon project.
 * Copyright 2025 Edward V. Emelianov <edward.emelianoff@gmail.com>.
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

#include <ctype.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <usefull_macros.h>

#include "mainweather.h"
#include "sensors.h"
#include "server.h"

// server's sockets: net and local (UNIX)
static sl_sock_t *netsocket = NULL, *localsocket;
volatile sig_atomic_t exitjob = 0, forbidobs = 0, permitobs = 0;

// connection record (for spamers detection); one record for each IP connected
typedef struct{
    char ip[INET_ADDRSTRLEN];
    time_t times[MAX_CONN_FREQ];
    int count;
    int rejected; // ==1 if this IP was rejected
} conn_rec_t;

// connection history: MAX_CLIENTS + 1 for reserve
#define CONN_HIST_LEN  ((MAX_CLIENTS) + 1)
static conn_rec_t conn_history[CONN_HIST_LEN] = {0};

static int check_spammer(const char *ip, int *rejected){
    if(!ip || !*ip) return FALSE;
    time_t now = time(NULL);
    conn_rec_t *slot = NULL; // slot for current IP
    conn_rec_t *oldest = &conn_history[0]; // oldest slot
    // oldest time
    time_t oldest_last_seen = (oldest->count > 0) ? oldest->times[oldest->count - 1] : 0;

    // 1. Search existing slot for current IP, also searching free and oldest slots
    for(int i = 0; i < CONN_HIST_LEN; ++i){
        if(conn_history[i].count > 0 && strcmp(conn_history[i].ip, ip) == 0){ // we found this IP
            slot = &conn_history[i];
            break;
        }
        // no connections or too old?
        time_t last_seen = (conn_history[i].count > 0) ? conn_history[i].times[conn_history[i].count - 1] : 0;
        if(now - last_seen >= 60){ // we can use this slot as it is too old or free
            conn_history[i].count = 0;
            if(!slot) slot = &conn_history[i];
        }else if(last_seen < oldest_last_seen){
            oldest_last_seen = last_seen;
            oldest = &conn_history[i];
        }
    }

    // 2. If we didn't find neither slot for this IP, nor free slot, use oldest
    if(!slot){
        slot = oldest;
        slot->count = 0;
    }

    if(slot->count == 0){ // init free slot
        snprintf(slot->ip, sizeof(slot->ip)-1, "%s", ip);
    }else{
        // 3. Leave only tries for last 60 seconds
        int valid = 0;
        for(int i = 0; i < slot->count; ++i){
            if(now - slot->times[i] < 60){
                slot->times[valid++] = slot->times[i];
            }
        }
        slot->count = valid;
    }

    // return old value of `rejected`
    if(rejected) *rejected = slot->rejected;
    // 4. Move history and fix last try for spammer
    if(slot->count >= MAX_CONN_FREQ){
        for(int i = 1; i < MAX_CONN_FREQ; ++i){
            slot->times[i - 1] = slot->times[i];
        }
        slot->times[MAX_CONN_FREQ - 1] = now;
        slot->rejected = TRUE;
        return TRUE; // spammer detected
    }

    slot->rejected = FALSE;
    slot->times[slot->count++] = now;
    return FALSE; // all OK now
}

// show user current time
static sl_sock_hresult_e timehandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, _U_ const char *req){
    if(!client) return RESULT_FAIL;
    char buf[32];
    snprintf(buf, 31, "UNIXT=%.3f\n", sl_dtime());
    sl_sock_sendstrmessage(client, buf);
    return RESULT_SILENCE;
}

#define SSZ_    (PATH_MAX + 256)
static void send_plugin_name(int N, sensordata_t *d, sl_sock_t *client){
    if(!d || !client) return;
    char buf[SSZ_];
    if(d->path[0]) snprintf(buf, SSZ_, "PLUGIN[%d]=%s @ %s\nNVALUES[%d]=%d\n", N, d->name, d->path, N, d->Nvalues);
    else snprintf(buf, SSZ_, "PLUGIN[%d]=%s\nNVALUES[%d]=%d\n", N, d->name, N, d->Nvalues);
    sl_sock_sendstrmessage(client, buf);
}

// show all connected libraries
static sl_sock_hresult_e listhandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, _U_ const char *req){
    if(!client) return RESULT_FAIL;

    int N = get_nplugins();
    if(N < 1) return RESULT_FAIL;
    sensordata_t *d = NULL;
    for(int i = 0; i < N; ++i){
        if(!(d = get_plugin(i))) continue;
        send_plugin_name(i, d, client);
    }
    return RESULT_SILENCE;
}

// get N'th plugin or send error message
sensordata_t *get_plugin_w_message(sl_sock_t *client, int N){
    char buf[FULL_LEN];
    sensordata_t *s = NULL;
    if(!(s = get_plugin(N)) || (s->Nvalues < 1)){
        snprintf(buf, FULL_LEN, "Can't get plugin[%d]\n", N);
        sl_sock_sendstrmessage(client, buf);
        return NULL;
    }
    send_plugin_name(N, s, client);
    return s;
}

/**
 * @brief showdata - send to client sensor's data
 * @param client  - client data
 * @param N - -1 for common data or station index for specific meteo
 */
static void showdata(sl_sock_t *client, int N){
    char buf[FULL_LEN];
    val_t v;
    int Ncoll = 0;
    sensordata_t *s = NULL;
    if(N < 0){
        Ncoll = collected_amount();
    }else{
        s = get_plugin_w_message(client, N);
        if(!s) return;
        Ncoll = s->Nvalues;
    }
    time_t oldest = time(NULL) - 2 * WeatherConf.ahtung_delay, mstm = 0;

    for(int i = 0; i < Ncoll; ++i){
        int ans = 0;
        if(N < 0) ans = get_collected(&v, i);
        else ans = s->get_value(s, &v, i);
        if(!ans){ DBG("Can't get %dth value", i); continue; }
        // hide old and broken sensors data
        if(v.time < oldest || v.sense > VAL_UNNECESSARY){ /*DBG("%dth value is too old", i);*/ continue; }
        if(1 > format_sensval(&v, buf, FULL_LEN, N)){ DBG("Can't format %d", i); continue; }
        //DBG("formatted: '%s'", buf);
        sl_sock_sendstrmessage(client, buf);
        sl_sock_sendbyte(client, '\n');
        if(v.time > mstm) mstm = v.time;
    }
    // also send FORCE flag if have
    if(N < 0 && is_forbidden()) sl_sock_sendstrmessage(client, "FORBID  =                    1 / Observations are forbidden by operator\n");
    if(mstm){
        if(0 < format_msrmttm(mstm, buf, FULL_LEN, N)){ // send mean measuring time
            //DBG("Formatted time: '%s'", buf);
            sl_sock_sendstrmessage(client, buf);
            sl_sock_sendbyte(client, '\n');
        }
    }
}


// get meteo data
static sl_sock_hresult_e gethandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, const char *req){
    if(!client) return RESULT_FAIL;

    int N = get_nplugins();
    if(N < 1) return RESULT_FAIL;
    if(!req) showdata(client, -1);
    else{
        int n;
        if(!sl_str2i(&n, req) || n < 0 || n >= N) return RESULT_BADVAL;
        showdata(client, n);
    }
    return RESULT_SILENCE;
}

// get parameters' level
static sl_sock_hresult_e getlvlhandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, const char *req){
    if(!client)return RESULT_FAIL;

    int N = get_nplugins();
    if(N < 1) return RESULT_FAIL;
    val_t v;
    char buf[FULL_LEN];
    if(!req){ // level of collected parameters
        DBG("User asks for collected");
        int Ncoll = collected_amount();
        if(Ncoll < 1) return RESULT_FAIL;
        for(int i = 0; i < Ncoll; ++i){
            if(!get_collected(&v, i)){ DBG("Can't get %dth value", i); continue; }
            if(1 > format_senssense(&v, buf, FULL_LEN, -1)){ DBG("Can't format"); continue; }
            sl_sock_sendstrmessage(client, buf);
            sl_sock_sendbyte(client, '\n');
        }
    }else{
        int n;
        if(!sl_str2i(&n, req) || n < 0 || n >= N) return RESULT_BADVAL;
        DBG("User asks for %d", n);
        sensordata_t *s = get_plugin_w_message(client, n);
        if(!s) return RESULT_SILENCE;
        for(int i = 0; i < s->Nvalues; ++i){
            if(!s->get_value(s, &v, i)) continue;
            if(1 > format_senssense(&v, buf, FULL_LEN, n)){ DBG("Can't format"); continue; }
            sl_sock_sendstrmessage(client, buf);
            sl_sock_sendbyte(client, '\n');
        }
    }
    return RESULT_SILENCE;
}

// set parameters' level; format: setlevel=N1:par=level,...,N1:par=level...
// Nx - "station" number, par - parameter name (like "HUMIDITY"), level - new level (0..3)
static sl_sock_hresult_e setlvlhandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, const char *req){
    if(!client) return RESULT_FAIL;

    int N = get_nplugins();
    if(N < 1) return RESULT_FAIL;
    if(!req) return RESULT_BADVAL;
    sl_sock_hresult_e result = RESULT_OK;
    char *s = (char *)req;
    while(*s){
        while (isspace(*s) || *s == ',') s++;
        if (!*s) break;
        // get station number
        char *end;
        long st_num = strtol(s, &end, 10);
        if(s == end) break;
        s = end;
        // wait for ':'
        while (isspace(*s)) s++;
        if(*s != ':') break;
        ++s;
        DBG("ST %ld:\n", st_num);
        sensordata_t *sd;
        if(st_num < 0 || st_num >= N || !(sd = get_plugin((int)st_num))){
            result = RESULT_BADVAL;
            break;
        }
        while(1){
            while(isspace(*s)) ++s;
            if(*s == '\0') break;
            if(isdigit((unsigned char)*s)) break; // - next block
            const char *par_start = s;
            while(isalnum(*s)) ++s;
            if(par_start == s) break;
            int l = (int)(s - par_start);
            DBG("  par: %.*s = ", l, par_start);
            if(l > KEY_LEN){
                result = RESULT_BADVAL;
                break;
            }
            char buf[KEY_LEN + 1];
            memcpy(buf, par_start, l);
            buf[l] = 0;
            int validx = find_val_by_name(sd, buf);
            // search for given value
            if(validx < 0){
                result = RESULT_BADVAL;
                break;
            }
            while(isspace(*s)) ++s;
            // fait for '='
            if(*s != '='){
                result = RESULT_BADVAL;
                break;
            }
            ++s;
            // get new level
            while(isspace(*s)) s++;
            long val = strtol(s, &end, 10);
            if(s == end){
                result = RESULT_BADVAL;
                break;
            }
            s = end;
            val_t oldval;
            int olds = -1;
            if(sd->get_value && sd->get_value(sd, &oldval, validx)) olds = oldval.sense;
            DBG("%ld\n", val);
            if(!change_val_sense(sd, validx, (valsense_t)val)){
                result = RESULT_BADVAL;
                break;
            }
            LOGWARN("Change '%s' of '%s' sense from %d to %ld", sd->name, buf, olds, val);
            while(isspace((unsigned char)*s)) s++;
            if(*s == ','){ // omit delimeter
                ++s;
                continue;
            }else{
                if(*s == ';') ++s; // omit ; as block's end
                break;
            }
        }
    }
    return result;
}

static sl_sock_hresult_e forbidhandler(sl_sock_t *client, sl_sock_hitem_t *item, const char *req){
    char buf[256];
    if(!client) return RESULT_FAIL;

    if(req){ // setter
        int l;
        if(!sl_str2i(&l, req)) return RESULT_BADVAL;
        if(l) forbidobs = 1;
        else permitobs = 1;
        LOGWARN("Manual set by socket command FORBID=%d", l);
    }
    snprintf(buf, 256, "%s = %d\n", item->key, is_forbidden());
    sl_sock_sendstrmessage(client, buf);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e forceoffhandler(sl_sock_t *client, sl_sock_hitem_t *item, const char *req){
    char buf[256];
    if(!client) return RESULT_FAIL;

    int flag = -1;
    if(req){ // setter
        if(!sl_str2i(&flag, req) || flag < 0 || flag > 1) return RESULT_BADVAL;
    }
    snprintf(buf, 256, "%s = %d\n", item->key, force_off(flag));
    sl_sock_sendstrmessage(client, buf);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e wlevhandler(sl_sock_t *client, sl_sock_hitem_t *item, const char *req){
    char buf[256];
    if(!client) return RESULT_FAIL;

    int newlevel = -1;
    if(req){ // setter
        if(!sl_str2i(&newlevel, req) || newlevel < 0 || newlevel > WEATHER_PROHIBITED) return RESULT_BADVAL;
    }
    snprintf(buf, 256, "%s = %d\n", item->key, weather_level(newlevel));
    sl_sock_sendstrmessage(client, buf);
    return RESULT_SILENCE;
}

static sensordata_t *get_sd_by_num(const char *req, int *Num){
    int N;
    if(!req || !sl_str2i(&N, req) || N < 0) return NULL;
    if(Num) *Num = N;
    return get_plugin(N);
}

static sl_sock_hresult_e mutehandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, const char *req){
    if(!client) return RESULT_FAIL;
    sensordata_t *sd = get_sd_by_num(req, NULL);
    if(!sd) return RESULT_BADVAL;
    if(!station_mute(sd)) return RESULT_FAIL;
    return RESULT_OK;
}

static sl_sock_hresult_e unmutehandler(sl_sock_t *client, _U_ sl_sock_hitem_t *item, const char *req){
    if(!client) return RESULT_FAIL;
    sensordata_t *sd = get_sd_by_num(req, NULL);
    if(!sd) return RESULT_BADVAL;
    if(!station_unmute(sd)) return RESULT_FAIL;
    return RESULT_OK;
}

static sl_sock_hresult_e ismutedhandler(sl_sock_t *client, sl_sock_hitem_t *item, const char *req){
    if(!client) return RESULT_FAIL;
    int N;
    sensordata_t *sd = get_sd_by_num(req, &N);
    if(!sd) return RESULT_BADVAL;
    char buf[256];
    snprintf(buf, 256, "%s[%d] = %d\n", item->key, N, station_is_muted(sd));
    sl_sock_sendstrmessage(client, buf);
    return RESULT_SILENCE;
}

// graceful closing socket: let client know that he's told to fuck off
static void toomuch(int fd){
    const char m[] = "Try later: too much clients connected\n";
    send(fd, m, sizeof(m)-1, MSG_NOSIGNAL);
    shutdown(fd, SHUT_WR);
    DBG("shutdown");
    LOGWARN("Client fd=%d tried to connect after MAX reached", fd);
}
// new connections handler (return FALSE to reject client)
static int connected(sl_sock_t *c){
    if(c->type == SOCKT_UNIX){
        LOGMSG("New local client fd=%d connected", c->fd);
        return TRUE;
    }
    // check for flood
    int rejected;
    if(check_spammer(c->IP, &rejected)){
        c->data = (void*)((intptr_t)1);
        if(!rejected){ // don't flood into logs
            LOGWARN("Reject spammer IP=%s (fd=%d): > %d connections/min", c->IP, c->fd, MAX_CONN_FREQ);
        }
        return FALSE;
    }
    LOGMSG("New client fd=%d, IP=%s connected", c->fd, c->IP);
    return TRUE;
}

// disconnected handler
static void disconnected(sl_sock_t *c){
    if(c->type == SOCKT_UNIX) LOGMSG("Disconnected local client fd=%d", c->fd);
    else{
        if(!c->data) LOGMSG("Disconnected client fd=%d, IP=%s", c->fd, c->IP);
        else c->data = NULL;
    }
}

static sl_sock_hresult_e defhandler(struct sl_sock *s, const char *str){
    if(!s || !str) return RESULT_FAIL;
    sl_sock_sendstrmessage(s, "You entered wrong command:\n```\n");
    sl_sock_sendstrmessage(s, str);
    sl_sock_sendstrmessage(s, "\n```\nTry \"help\"\n");
    return RESULT_SILENCE;
}

#define COMMONHANDLERS \
    {gethandler,  "get",  "get all meteo or only for given plugin number", NULL}, \
    {getlvlhandler,"chklevel",  "check 'sense level' of given plugin parameters", NULL}, \
    {listhandler, "list", "show all opened plugins", NULL}, \
    {timehandler, "time", "get server's UNIX time", NULL},

// handlers for network and local (UNIX) sockets
static sl_sock_hitem_t nethandlers[] = { // net - only getters and client-only setters
    COMMONHANDLERS
    {NULL, NULL, NULL, NULL}
};
static sl_sock_hitem_t localhandlers[] = { // local - full amount of setters/getters
    {forbidhandler, "forbid", "get/set/clear MANUAL FORBID flag", NULL},
    {forceoffhandler, "forceoff", "get/set/clear FORCE SHUTDOWN flag", NULL},
    {setlvlhandler, "setlevel", "set 'sense level' (0..3) for given plugin parameters, e.g. setlevel=1:WIND=3,HUMIDITY=3 - disable fields for station 1", NULL},
    {wlevhandler, "weathlevel", "set/get current weather level (0..3): good/bad/terrible/prohibited", NULL},
    {ismutedhandler, "ismuted", "==1 if station is muted", NULL},
    {mutehandler, "mute", "pause station's data capture", NULL},
    {unmutehandler, "unmute", "continue station's data capture", NULL},
    COMMONHANDLERS
    {NULL, NULL, NULL, NULL}
};

int start_servers(const char *netnode, const char *sockpath){
    if(!netnode || !sockpath){
        LOGERR("start_servers(): need arguments");
        return FALSE;
    }
    netsocket = sl_sock_run_server(SOCKT_NET, netnode, BUFSIZ, nethandlers);
    if(!netsocket){
        LOGERR("start_servers(): can't run network socket");
        return FALSE;
    }
    DBG("Network server started");
    localsocket = sl_sock_run_server(SOCKT_UNIX, sockpath, BUFSIZ, localhandlers);
    if(!localsocket){
        LOGERR("start_servers(): can't run local socket");
        return FALSE;
    }
    DBG("Local server started");
    sl_sock_changemaxclients(netsocket, MAX_CLIENTS);
    sl_sock_changemaxclients(localsocket, 1);
    sl_sock_maxclhandler(netsocket, toomuch);
    sl_sock_maxclhandler(localsocket, toomuch);
    sl_sock_connhandler(netsocket, connected);
    sl_sock_connhandler(localsocket, connected);
    sl_sock_dischandler(netsocket, disconnected);
    sl_sock_dischandler(localsocket, disconnected);
    sl_sock_defmsghandler(netsocket, defhandler);
    sl_sock_defmsghandler(localsocket, defhandler);
    // TODO: change usefull_macros library for closing stalling clients!!!
    // sl_sock_clienttimeout(netsocket, CLIENT_TIMEOUT);
    // now run checking cycle
    int Nplugins = get_nplugins();
    time_t tstart = time(NULL), tcur;
    while(0 == exitjob){
        for(int i = 0; i < Nplugins; ++i){
            sensordata_t *s = get_plugin(i);
            if(sensor_alive(s)) continue;
            // sensor isn't inited - try to do it
            if(s){
                LOGWARN("Sensor %s isn't alive, kill and try to reinit", s->path);
                s->kill(s); // clear resources
                if(s->init){
                    if(s->init(s)){
                        if(s->path[0]) LOGMSG("Sensor %s reinited @ %s", s->name, s->path);
                        else LOGMSG("Sensor %s reinited", s->name);
                    }else LOGWARN("Can't reinit");
                }
            }
        }
        // "sleep" for `reinit_delay` seconds, checking flags & clients
        //time_t last_client_checkt = 0;
        while((tcur = time(NULL)) - tstart < WeatherConf.reinit_delay){
            if(forbidobs){
                forbid_observations(1);
                forbidobs = 0;
                LOGWARN("User set observations FORBIDDEN");
            }else if(permitobs){
                forbid_observations(0);
                permitobs = 0;
                LOGWARN("User set observations PERMITTED");
            }
            usleep(10000);
        }
        tstart = tcur;
    }
    sl_sock_delete(&localsocket);
    sl_sock_delete(&netsocket);
    closeplugins();
    LOGMSG("Server sockets destroyed");
    return TRUE;
}

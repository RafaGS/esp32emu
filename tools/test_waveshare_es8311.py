#!/usr/bin/env python3
"""Native Waveshare ES8311 ownership/fault regression (100 and 1000 Hz).

Compiles the actual repository speaker.c and its header using deterministic
host mocks, pthreads, address/undefined-behavior sanitizers. No ESP-IDF,
firmware, flash, or target execution is required.
"""
from __future__ import annotations
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

FILES=("components/emu/speaker.c","components/emu/include/emu/speaker.h")

def check(condition,message):
    if not condition:raise RuntimeError(message)

def file_hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

CASES = (
    [(f"INIT{i:02}", label) for i, label in enumerate((
        "invalid rate/render, cold stop and valid start",
        "I2C init error",
        "BSP audio init error",
        "descriptor allocation failure",
        "codec open error / uncertain partial open",
        "volume initialization error / close succeeds",
        "task creation error / close succeeds",
        "volume initialization error / close fails",
        "task creation error / close fails",
    ), 1)]
    + [(f"OWN{i:02}", label) for i, label in enumerate((
        "cold stop idempotent",
        "worker notification gate and stop before callback",
        "identical start idempotent, incompatible start refused",
        "reopen after ACK before old self-delete completes",
        "five clean start/stop cycles with one descriptor",
        "timeout before first worker execution",
        "timeout within render callback",
        "timeout within codec write",
        "timeout within codec close",
        "timeout across tick-counter wrap",
        "close failure latches failed state",
        "reopen error retains descriptor",
        "reopen task creation failure closes once",
        "reopen with different callback and rate",
        "timeout during silent-drain delay",
        "ACK exactly at stop deadline; retry observes ACK",
    ), 1)]
    + [(f"WR{i:02}", label) for i, label in enumerate((
        "returned write failure / successful close / silent drain",
        "returned write failure / failed close / silent drain",
        "stop timeout during write-error close / success",
        "stop timeout during write-error close / failure",
        "write failure after stop request",
        "high-rate fallback never uses zero delay",
    ), 1)]
    + [(f"PCM{i:02}", label) for i, label in enumerate((
        "dual mono, extremes, live volume/mute clamps",
        "short/zero/negative/excess reported frame count",
        "requested nonstandard rate, exact byte count",
        "606 PCM/volume combinations against int64 oracle",
    ), 1)]
    + [("CTRL01", "2000 synchronized concurrent volume/mute updates")]
    + [(f"NVS{i:02}", label) for i, label in enumerate((
        "default percentage and read-open failure",
        "valid restore and redundant write suppression",
        "invalid stored volume and nonzero mute",
        "only volume present",
        "only mute present",
        "save open failure / retry",
        "save volume failure / retry",
        "save mute failure / retry",
        "save commit failure / retry",
    ), 1)]
)

HARNESS = r'''#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mock.h"
#include "speaker.c" /* real patched source, not a rewritten model */

/*
 * Deterministic cooperative scheduler over actual host threads. Every
 * boundary yields to the controller using a pair of semaphores. The main
 * task advances at most one runnable boundary for every simulated tick.
 * No host wall-clock sleep or scheduling luck determines a timeout.
 */
enum event { EV_WAIT=1, EV_RENDER, EV_WRITE, EV_CLOSE, EV_DELAY, EV_DELETE, EV_EXIT };
#define BIT_EVENT(e) (1u << (unsigned)(e))
struct mock_task {
    pthread_t thread;
    sem_t arrived, resume;
    TaskFunction_t fn;
    void *arg;
    enum event event;
    bool notified, joined;
};
static struct mock_task tasks[8], *active;
static _Thread_local struct mock_task *self;
static unsigned task_count, task_calls, notify_calls, delete_calls;
static unsigned blocked_events, ctrl_delays, worker_delays, unblock_at_delay;
static uint64_t worker_ticks;
static TickType_t clock_ticks;
static int fail_i2c, fail_audio, fail_descriptor, fail_open, fail_vol, fail_task;
static int fail_write, fail_close;
static unsigned i2c_calls,audio_calls,descriptor_calls,open_calls,vol_calls,write_calls,close_calls;
static unsigned worker_closes, control_closes, render_calls, alt_render_calls;
static unsigned codec_token;
enum codec_state { CODEC_CLOSED, CODEC_OPEN, CODEC_UNCERTAIN };
static enum codec_state codec_state;
static esp_codec_dev_sample_info_t last_fs;
static int16_t last_pcm[512];
static char events[8192];
static size_t events_len;
static int reported_frames=256, produced_frames=256;
static int16_t left_sample=12000,right_sample=4000;
static bool vary_samples;
static int fail_nvs_open, fail_nvs_volume, fail_nvs_muted, fail_nvs_commit;
static bool have_volume,have_muted,nvs_live;
static uint8_t stored_volume,stored_muted;
static uint8_t pending_volume,pending_muted;
static bool pending_v,pending_m;
static unsigned nvs_reads,nvs_writes,nvs_closes,nvs_gets,nvs_sets_v,nvs_sets_m,nvs_commits;
static nvs_open_mode_t nvs_mode;

static void record(char c)
{
    assert(events_len+1<sizeof(events));
    events[events_len++]=c;
    events[events_len]=0;
}
static void sem_wait_ok(sem_t *s)
{
    int ret;
    do { ret=sem_wait(s); } while(ret<0 && errno==EINTR);
    assert(ret==0);
}
static void pause_worker(enum event e)
{
    assert(self);
    self->event=e;
    assert(sem_post(&self->arrived)==0);
    sem_wait_ok(&self->resume);
}
static void *task_entry(void *arg)
{
    self=arg;
    self->fn(self->arg);
    /* In real FreeRTOS vTaskDelete(NULL) never returns. */
    assert(!"speaker worker returned without self-deletion");
    return NULL;
}
static void advance(struct mock_task *t)
{
    assert(t && !t->joined && t->event!=EV_EXIT);
    assert(sem_post(&t->resume)==0);
    sem_wait_ok(&t->arrived);
}
static void expect_event(enum event e) { assert(active && active->event==e); }
static void advance_to(enum event e) { advance(active); expect_event(e); }
static void reap(struct mock_task *t)
{
    assert(!t->joined);
    assert(t->event==EV_DELETE);
    advance(t);
    assert(t->event==EV_EXIT);
    assert(pthread_join(t->thread,NULL)==0);
    assert(sem_destroy(&t->arrived)==0 && sem_destroy(&t->resume)==0);
    t->joined=true;
}
static void done(void)
{
    for(unsigned i=0;i<task_count;i++) if(!tasks[i].joined) reap(&tasks[i]);
    assert(!nvs_live);
}

const char *esp_err_to_name(esp_err_t e){(void)e;return "injected";}
void mock_log(const char *tag,const char *fmt,...){(void)tag;(void)fmt;}
esp_err_t bsp_i2c_init(void)
{
    assert(!self && ++i2c_calls==1);
    record('I');
    return fail_i2c ? 101 : ESP_OK;
}
esp_err_t bsp_audio_init(const i2s_std_config_t *cfg)
{
    assert(!self && cfg==NULL && i2c_calls==1 && !fail_i2c && ++audio_calls==1);
    record('A');
    return fail_audio ? 102 : ESP_OK;
}
esp_codec_dev_handle_t bsp_audio_codec_speaker_init(void)
{
    assert(!self && audio_calls==1 && !fail_audio && ++descriptor_calls==1);
    record('S');
    return fail_descriptor ? NULL : &codec_token;
}
int esp_codec_dev_open(esp_codec_dev_handle_t c,esp_codec_dev_sample_info_t *fs)
{
    assert(!self && c==&codec_token && descriptor_calls==1 && codec_state==CODEC_CLOSED);
    assert(fs && fs->bits_per_sample==16 && fs->channel==2 && fs->sample_rate>0);
    assert(fs->channel_mask==0 && fs->mclk_multiple==0);
    last_fs=*fs; open_calls++; record('O');
    /* Model worst-case partial initialization on a returned open error. */
    codec_state=fail_open ? CODEC_UNCERTAIN : CODEC_OPEN;
    return fail_open ? 104 : ESP_CODEC_DEV_OK;
}
int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t c,int v)
{
    assert(!self && c==&codec_token && codec_state==CODEC_OPEN && v==100);
    vol_calls++; record('V');
    return fail_vol ? 105 : ESP_CODEC_DEV_OK;
}
int esp_codec_dev_write(esp_codec_dev_handle_t c,void *buf,int len)
{
    assert(self && self==active && c==&codec_token && codec_state==CODEC_OPEN);
    assert(buf && len==(int)sizeof(last_pcm));
    write_calls++; record('W');
    memcpy(last_pcm,buf,sizeof(last_pcm));
    pause_worker(EV_WRITE);
    return fail_write ? 106 : ESP_CODEC_DEV_OK;
}
int esp_codec_dev_close(esp_codec_dev_handle_t c)
{
    assert(c==&codec_token && codec_state==CODEC_OPEN);
    close_calls++; record('C');
    if(self) {
        assert(self==active);
        worker_closes++;
        pause_worker(EV_CLOSE);
    } else {
        control_closes++;
        assert(atomic_load(&s_state)==AUDIO_STARTING);
    }
    codec_state=fail_close ? CODEC_UNCERTAIN : CODEC_CLOSED;
    return fail_close ? 107 : ESP_CODEC_DEV_OK;
}
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn,const char *name,uint32_t stack,
                                  void *arg,UBaseType_t prio,TaskHandle_t *out,BaseType_t core)
{
    assert(!self && fn==speaker_task && strcmp(name,"speaker")==0);
    assert(stack==4096 && prio==8 && core==0 && arg==NULL && out);
    assert(codec_state==CODEC_OPEN && atomic_load(&s_state)==AUDIO_STARTING);
    task_calls++; record('T');
    if(fail_task) return 0;
    assert(task_count<sizeof(tasks)/sizeof(tasks[0]));
    struct mock_task *t=&tasks[task_count++];
    assert(!active || active->event==EV_DELETE || active->event==EV_EXIT);
    t->fn=fn;t->arg=arg;active=t;
    assert(sem_init(&t->arrived,0,0)==0 && sem_init(&t->resume,0,0)==0);
    assert(pthread_create(&t->thread,NULL,task_entry,t)==0);
    sem_wait_ok(&t->arrived);
    assert(t->event==EV_WAIT && !t->notified);
    *out=t;
    return pdPASS;
}
BaseType_t xTaskNotifyGive(TaskHandle_t t)
{
    assert(!self && t==active && t->event==EV_WAIT && !t->notified);
    assert(atomic_load(&s_state)==AUDIO_RUNNING);
    assert(s_render && s_rate>0);
    t->notified=true; notify_calls++; record('N');
    return pdPASS;
}
uint32_t ulTaskNotifyTake(BaseType_t clear,TickType_t ticks)
{
    assert(self && clear==pdTRUE && ticks==portMAX_DELAY);
    assert(atomic_load(&s_state)==AUDIO_STARTING);
    pause_worker(EV_WAIT);
    assert(self->notified);
    return 1;
}
TickType_t xTaskGetTickCount(void){assert(!self);return clock_ticks;}
void vTaskDelay(TickType_t ticks)
{
    assert(ticks>0);
    if(self) {
        assert(self==active);
        worker_delays++;worker_ticks+=ticks;
        pause_worker(EV_DELAY);
    } else {
        assert(ticks==1);
        ctrl_delays++;clock_ticks+=ticks;
        if(unblock_at_delay && ctrl_delays==unblock_at_delay)blocked_events=0;
        if(active && active->event!=EV_EXIT && active->event!=EV_DELETE &&
           !(blocked_events & BIT_EVENT(active->event))) advance(active);
    }
}
void vTaskDelete(TaskHandle_t task)
{
    assert(self && task==NULL);
    assert(atomic_load(&s_state)==AUDIO_IDLE || atomic_load(&s_state)==AUDIO_FAILED);
    delete_calls++;
    pause_worker(EV_DELETE);
    /* No further driver or buffer accesses, including if active changed. */
    self->event=EV_EXIT;
    assert(sem_post(&self->arrived)==0);
    pthread_exit(NULL);
}

esp_err_t nvs_open(const char *ns,nvs_open_mode_t mode,nvs_handle_t *out)
{
    assert(!self && !nvs_live && !strcmp(ns,"speaker") && out);
    if(mode==NVS_READONLY)nvs_reads++;else{assert(mode==NVS_READWRITE);nvs_writes++;}
    if(fail_nvs_open)return 108;
    nvs_live=true;nvs_mode=mode;pending_v=pending_m=false;*out=42;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t h,const char *key,uint8_t *out)
{
    assert(nvs_live && h==42 && nvs_mode==NVS_READONLY && out);
    nvs_gets++;
    if(!strcmp(key,"volume")){if(!have_volume)return 109;*out=stored_volume;}
    else{assert(!strcmp(key,"muted"));if(!have_muted)return 109;*out=stored_muted;}
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t h,const char *key,uint8_t v)
{
    assert(nvs_live && h==42 && nvs_mode==NVS_READWRITE);
    if(!strcmp(key,"volume")) {
        assert(v<=100);nvs_sets_v++;
        if(fail_nvs_volume)return 110;
        pending_volume=v;pending_v=true;
    } else {
        assert(!strcmp(key,"muted") && v<=1);nvs_sets_m++;
        if(fail_nvs_muted)return 111;
        pending_muted=v;pending_m=true;
    }
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h)
{
    assert(nvs_live && h==42 && nvs_mode==NVS_READWRITE && pending_v && pending_m);
    nvs_commits++;
    if(fail_nvs_commit)return 112;
    stored_volume=pending_volume; stored_muted=pending_muted;have_volume=have_muted=true;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h)
{
    assert(nvs_live && h==42);
    nvs_live=false;nvs_closes++;
}

static int render(int16_t *dst,int frames)
{
    assert(self && self==active && frames==256 && dst);
    render_calls++;
    pause_worker(EV_RENDER);
    assert(produced_frames>=0 && produced_frames<=frames);
    for(int i=0;i<produced_frames;i++){
        dst[2*i]=vary_samples?(int16_t)(i*10):left_sample;
        dst[2*i+1]=vary_samples?(int16_t)(i*10+2):right_sample;
    }
    return reported_frames;
}
static int other_render(int16_t *d,int n){alt_render_calls++;return render(d,n);}
static void start(int rate)
{
    assert(speaker_start(rate,render));
    assert(atomic_load(&s_state)==AUDIO_RUNNING && s_codec==&codec_token);
    expect_event(EV_WAIT);
    assert(last_fs.sample_rate==(uint32_t)rate && active->notified);
}
static void stop_ok(void)
{
    assert(speaker_stop());
    assert(atomic_load(&s_state)==AUDIO_IDLE && codec_state==CODEC_CLOSED);
    expect_event(EV_DELETE);
}
static void failed(void)
{
    unsigned n=task_calls,o=open_calls,c=close_calls,r=render_calls,w=write_calls;
    assert(atomic_load(&s_state)==AUDIO_FAILED);
    assert(!speaker_stop() && !speaker_start(22050,render));
    assert(n==task_calls && o==open_calls && c==close_calls && r==render_calls && w==write_calls);
}
static void pcm_all(int16_t value)
{
    for(size_t i=0;i<sizeof(last_pcm)/sizeof(last_pcm[0]);i++)assert(last_pcm[i]==value);
}
static void first_write(void){advance_to(EV_RENDER);advance_to(EV_WRITE);}
static void next_write(void){advance_to(EV_RENDER);advance_to(EV_WRITE);}

/* Independent process per test: each starts with real C static initializers. */
static void invalid_rate(void)
{
    assert(!speaker_start(0,render)&&!speaker_start(-1,render)&&!speaker_start(22050,NULL));
    assert(speaker_stop() && atomic_load(&s_state)==AUDIO_COLD && !events_len);
    start(22050);stop_ok();
}
static void init_failure(int stage)
{
    switch(stage){
        case 1:fail_i2c=1;break;
        case 2:fail_audio=1;break;
        case 3:fail_descriptor=1;break;
        case 4:fail_open=1;break;
        case 5:fail_vol=1;break;
        case 6:fail_task=1;break;
        case 7:fail_vol=fail_close=1;break;
        case 8:fail_task=fail_close=1;break;
        default:abort();
    }
    const char *expected[]={"","I","IA","IAS","IASO","IASOVC","IASOVTC","IASOVC","IASOVTC"};
    assert(!speaker_start(22050,render));
    assert(!strcmp(events,expected[stage]));
    assert(!task_count && !render_calls && !write_calls && !notify_calls && !delete_calls);
    assert(close_calls==(unsigned)(stage>=5) && close_calls==control_closes);
    assert(s_codec==(stage>=4?&codec_token:NULL));
    assert(codec_state==((stage==4||stage>=7)?CODEC_UNCERTAIN:CODEC_CLOSED));
    failed();
}
static void cold_stop(void)
{
    assert(speaker_stop() && speaker_stop() && !events_len);
}
static void gate_stop(void)
{
    start(22050);assert(!render_calls && !write_calls);
    assert(!strcmp(events,"IASOVTN"));
    stop_ok();assert(!render_calls && !write_calls && worker_closes==1);
    assert(speaker_stop() && close_calls==1);
}
static void start_idempotent(void)
{
    start(22050);
    assert(speaker_start(22050,render));
    assert(!speaker_start(44100,render)&&!speaker_start(22050,other_render));
    assert(task_calls==1 && open_calls==1 && notify_calls==1);
    first_write();stop_ok();
}
static void reopen_before_reap(void)
{
    start(22050);first_write();stop_ok();
    struct mock_task *old=active;
    start(44100);
    assert(i2c_calls==1 && audio_calls==1 && descriptor_calls==1 && open_calls==2);
    assert(vol_calls==2 && notify_calls==2 && task_count==2);
    reap(old); /* old worker self-deletes after new worker was created */
    first_write();stop_ok();
    assert(close_calls==2 && worker_closes==2 && !control_closes);
}
static void repeat_cycles(void)
{
    for(int i=0;i<5;i++){
        start(i&1?44100:22050);
        first_write();stop_ok();reap(active);
    }
    assert(i2c_calls==1 && audio_calls==1 && descriptor_calls==1);
    assert(open_calls==5 && write_calls==5 && close_calls==5 && delete_calls==5 && task_count==5);
}
static void stop_with_pending(enum event boundary,bool wrapped)
{
    if(wrapped)clock_ticks=UINT32_MAX-10;
    start(22050);
    if(boundary==EV_RENDER)advance_to(EV_RENDER);
    if(boundary==EV_WRITE)first_write();
    if(boundary==EV_CLOSE)first_write();
    blocked_events=BIT_EVENT(boundary);
    unsigned prev_delays=ctrl_delays;
    assert(!speaker_stop());
    expect_event(boundary);
    assert(ctrl_delays-prev_delays==pdMS_TO_TICKS(STOP_TIMEOUT_MS));
    assert(atomic_load(&s_state)==AUDIO_STOPPING && codec_state==CODEC_OPEN);
    assert(!delete_calls);
    unsigned prev_closes=close_calls;
    assert(!speaker_start(22050,render)&&!speaker_start(44100,render));
    assert(open_calls==1 && task_calls==1 && close_calls==prev_closes);
    assert(!speaker_stop()); /* repeat timeout, no new task/codec */
    assert(close_calls==prev_closes && !delete_calls);
    blocked_events=0;
    stop_ok();
    assert(worker_closes==1 && !control_closes && delete_calls==1);
    start(22050);stop_ok();assert(close_calls==2);
}
static void close_failure(void)
{
    start(22050);first_write();fail_close=1;
    assert(!speaker_stop());expect_event(EV_DELETE);
    assert(codec_state==CODEC_UNCERTAIN && atomic_load(&s_fault));
    assert(worker_closes==1 && !control_closes);
    failed();
}
static void write_failure(bool close_fails, bool stop_during_close)
{
    start(22050);fail_write=1;fail_close=close_fails;
    first_write();advance_to(EV_CLOSE);
    assert(atomic_load(&s_fault)&&write_calls==1 && worker_closes==1);
    assert(!speaker_start(22050,render));
    if(stop_during_close) {
        blocked_events=BIT_EVENT(EV_CLOSE);
        assert(!speaker_stop());assert(atomic_load(&s_state)==AUDIO_STOPPING);
        expect_event(EV_CLOSE);assert(codec_state==CODEC_OPEN && close_calls==1);
        assert(!speaker_start(22050,render));
        blocked_events=0;
    } else {
        advance_to(EV_DELAY);
        for(int i=0;i<12;i++){
            advance_to(EV_RENDER);advance_to(EV_DELAY);
        }
        assert(render_calls==13 && worker_delays==13 && write_calls==1 && close_calls==1);
        assert(worker_ticks==(uint64_t)13*256*configTICK_RATE_HZ/22050 ||
               worker_ticks==13); /* min 1 tick for each sub-tick chunk */
        assert(atomic_load(&s_state)==AUDIO_RUNNING && !speaker_start(22050,render));
    }
    assert(!speaker_stop());expect_event(EV_DELETE);
    assert(codec_state==(close_fails?CODEC_UNCERTAIN:CODEC_CLOSED));
    assert(worker_closes==1 && close_calls==1 && write_calls==1 && delete_calls==1);
    failed();
}
static void stop_error_during_write(void)
{
    start(22050);first_write();fail_write=1;
    assert(!speaker_stop());expect_event(EV_DELETE);
    assert(worker_closes==1 && close_calls==1 && write_calls==1 && worker_delays==1);
    failed();
}
static void pcm_edges(void)
{
    start(22050);left_sample=right_sample=INT16_MIN;first_write();pcm_all(INT16_MIN);
    left_sample=right_sample=INT16_MAX;next_write();pcm_all(INT16_MAX);
    left_sample=INT16_MIN;right_sample=INT16_MAX;next_write();pcm_all(0);
    left_sample=10000;right_sample=-2000;next_write();pcm_all(4000);
    speaker_set_volume(50);next_write();pcm_all(1000);
    speaker_set_muted(true);next_write();pcm_all(0);
    speaker_set_volume(INT_MAX);assert(speaker_muted()&&speaker_volume()==100);
    next_write();pcm_all(0);
    speaker_set_muted(false);next_write();pcm_all(4000);
    speaker_set_volume(INT_MIN);assert(speaker_volume()==0);next_write();pcm_all(0);
    assert(!speaker_missing_frames());stop_ok();
}
static void pcm_underrun(void)
{
    start(22050);
    vary_samples=true;reported_frames=produced_frames=3;first_write();
    assert(last_pcm[0]==1 && last_pcm[1]==1 && last_pcm[2]==11 && last_pcm[4]==21);
    for(size_t i=4;i<512;i++)assert(last_pcm[i]==21);
    assert(speaker_missing_frames()==253);
    reported_frames=0;produced_frames=0;next_write();pcm_all(0);
    assert(speaker_missing_frames()==509);
    reported_frames=INT_MIN;next_write();pcm_all(0);
    assert(speaker_missing_frames()==765);
    reported_frames=INT_MAX;produced_frames=256;next_write();
    assert(last_pcm[510]==2551 && last_pcm[511]==2551 && speaker_missing_frames()==765);
    stop_ok();
}
static void pcm_at_odd_rate(void)
{
    start(22255);first_write();pcm_all(8000);
    assert(last_fs.sample_rate==22255 && !worker_delays);stop_ok();
}
static void nvs_default(void)
{
    speaker_load(-1);assert(speaker_volume()==0&&!speaker_muted());
    speaker_load(60);assert(speaker_volume()==77&&!speaker_muted());
    speaker_load(INT_MAX);assert(speaker_volume()==100&&!speaker_muted());
    fail_nvs_open=1;speaker_load(25);assert(speaker_volume()==50&&!speaker_muted());
    assert(nvs_reads==4&&nvs_closes==3&&nvs_gets==6&&!nvs_writes);
}
static void nvs_restore(void)
{
    have_volume=have_muted=true;stored_volume=63;stored_muted=1;
    speaker_load(0);assert(speaker_volume()==63&&speaker_muted());
    speaker_save();assert(!nvs_writes);
    speaker_set_muted(false);speaker_save();
    assert(nvs_writes==1 && nvs_commits==1 && stored_muted==0 && stored_volume==63);
    speaker_save();assert(nvs_writes==1);
}
static void nvs_bad_volume(void)
{
    have_volume=have_muted=true;stored_volume=255;stored_muted=7;
    speaker_load(25);assert(speaker_volume()==50 && speaker_muted());
    speaker_save();assert(nvs_commits==1&&stored_volume==50&&stored_muted==1);
}
static void nvs_partial(bool volume_only)
{
    have_volume=volume_only;have_muted=!volume_only;stored_volume=17;stored_muted=1;
    speaker_load(25);
    assert(speaker_volume()==(volume_only?17:50) && speaker_muted()==!volume_only);
    speaker_save();
    assert(nvs_commits==1&&stored_volume==(volume_only?17:50)&&stored_muted==!volume_only);
}
static void nvs_save_failure(int stage)
{
    speaker_load(25);speaker_set_volume(36);speaker_set_muted(true);
    switch(stage){
        case 1:fail_nvs_open=1;break;
        case 2:fail_nvs_volume=1;break;
        case 3:fail_nvs_muted=1;break;
        case 4:fail_nvs_commit=1;break;
        default:abort();
    }
    speaker_save();assert(nvs_writes==1 && s_saved_volume==-1&&s_saved_muted==-1);
    assert(nvs_sets_v==(unsigned)(stage>=2)&&nvs_sets_m==(unsigned)(stage>=3));
    assert(nvs_commits==(unsigned)(stage>=4)&&!nvs_live);
    fail_nvs_open=fail_nvs_volume=fail_nvs_muted=fail_nvs_commit=0;
    speaker_save();assert(nvs_writes==2&&stored_volume==36&&stored_muted==1);
    assert(s_saved_volume==36&&s_saved_muted==1);
    speaker_save();assert(nvs_writes==2);
}
static void reopen_failure(bool at_task)
{
    start(22050);stop_ok();reap(active);
    if(at_task)fail_task=1;else fail_open=1;
    assert(!speaker_start(44100,render));
    assert(i2c_calls==1 && audio_calls==1 && descriptor_calls==1 && open_calls==2);
    assert(task_count==1 && close_calls==(unsigned)(at_task?2:1));
    failed();
}
static void high_rate_fallback(void)
{
    start(192000);fail_write=1;first_write();advance_to(EV_CLOSE);advance_to(EV_DELAY);
    for(int i=0;i<5;i++){advance_to(EV_RENDER);advance_to(EV_DELAY);}
    assert(worker_delays==6 && worker_ticks>=6 && close_calls==1 && write_calls==1);
    assert(!speaker_stop());expect_event(EV_DELETE);failed();
}


static void reopen_new_callback(void)
{
    start(22050);first_write();stop_ok();reap(active);
    assert(speaker_start(44100,other_render));
    assert(speaker_start(44100,other_render) && !speaker_start(44100,render));
    first_write();assert(alt_render_calls==1 && render_calls==2);
    stop_ok();assert(i2c_calls==1 && descriptor_calls==1 && open_calls==2);
}
static void fault_delay_timeout(void)
{
    start(22050);fail_write=1;first_write();advance_to(EV_CLOSE);advance_to(EV_DELAY);
    assert(codec_state==CODEC_CLOSED && close_calls==1);
    blocked_events=BIT_EVENT(EV_DELAY);
    assert(!speaker_stop());expect_event(EV_DELAY);
    assert(atomic_load(&s_state)==AUDIO_STOPPING && !delete_calls);
    assert(!speaker_start(22050,render));
    assert(close_calls==1 && task_calls==1);
    blocked_events=0;
    assert(!speaker_stop());expect_event(EV_DELETE);failed();
    assert(close_calls==1 && write_calls==1);
}
static void ack_on_deadline(void)
{
    start(22050);first_write();
    blocked_events=BIT_EVENT(EV_CLOSE);
    unblock_at_delay=ctrl_delays+pdMS_TO_TICKS(STOP_TIMEOUT_MS);
    /* Last tick can deliver ACK after the last in-loop state check.
     * Returning a conservative timeout at this boundary is permissible.
     * A subsequent stop must observe ACK without touching the codec.
     */
    bool result=speaker_stop();
    assert(atomic_load(&s_state)==AUDIO_IDLE && codec_state==CODEC_CLOSED);
    expect_event(EV_DELETE);
    assert(result || ctrl_delays==unblock_at_delay);
    assert(speaker_stop() && close_calls==1 && delete_calls==1);
    start(22050);stop_ok();
}
static int16_t expected_pcm(int16_t l,int16_t r,int v)
{
    int64_t mono=((int64_t)l+r)/2;
    int64_t fixed=(int64_t)v*v*65536/10000;
    int64_t product=mono*fixed;
    /* Independent reference: floor division rather than signed shift. */
    return (int16_t)(product>=0?product/65536:-((-product+65535)/65536));
}
static void pcm_differential(void)
{
    static const int16_t pairs[][2]={
        {INT16_MIN,INT16_MIN},{INT16_MAX,INT16_MAX},{INT16_MIN,INT16_MAX},
        {-12345,678},{1,-5},{123,456}
    };
    start(22050);
    for(int v=0;v<=100;v++){
        speaker_set_volume(v);
        for(size_t p=0;p<sizeof(pairs)/sizeof(pairs[0]);p++){
            left_sample=pairs[p][0];right_sample=pairs[p][1];
            if(v==0 && p==0)first_write();else next_write();
            pcm_all(expected_pcm(left_sample,right_sample,v));
        }
    }
    assert(write_calls==606 && speaker_missing_frames()==0 && worker_delays==0);
    stop_ok();
}
static pthread_barrier_t control_barrier;
#define CONTROL_ROUNDS 2000
static void barrier(void)
{
    int r=pthread_barrier_wait(&control_barrier);
    assert(r==0 || r==PTHREAD_BARRIER_SERIAL_THREAD);
}
static void *vol_worker(void *arg)
{
    (void)arg;
    for(int i=0;i<CONTROL_ROUNDS;i++){barrier();speaker_set_volume(i%101);barrier();}
    return NULL;
}
static void *mute_worker(void *arg)
{
    (void)arg;
    for(int i=0;i<CONTROL_ROUNDS;i++){barrier();speaker_set_muted(i%2!=0);barrier();}
    return NULL;
}
static void concurrent_controls(void)
{
    pthread_t v,m;
    assert(pthread_barrier_init(&control_barrier,NULL,3)==0);
    assert(pthread_create(&v,NULL,vol_worker,NULL)==0);
    assert(pthread_create(&m,NULL,mute_worker,NULL)==0);
    for(int i=0;i<CONTROL_ROUNDS;i++){
        speaker_set_volume((i+1)%101);
        speaker_set_muted(i%2==0);
        barrier();barrier();
        assert(speaker_volume()==i%101 && speaker_muted()==(i%2!=0));
    }
    assert(pthread_join(v,NULL)==0 && pthread_join(m,NULL)==0);
    assert(pthread_barrier_destroy(&control_barrier)==0);
}

#define CASE(name,code) if(!strcmp(argv[1],name)){code;goto passed;}
int main(int argc,char **argv)
{
    if(argc!=2)return 2;
    CASE("INIT01",invalid_rate())
    CASE("INIT02",init_failure(1))
    CASE("INIT03",init_failure(2))
    CASE("INIT04",init_failure(3))
    CASE("INIT05",init_failure(4))
    CASE("INIT06",init_failure(5))
    CASE("INIT07",init_failure(6))
    CASE("INIT08",init_failure(7))
    CASE("INIT09",init_failure(8))
    CASE("OWN01",cold_stop())
    CASE("OWN02",gate_stop())
    CASE("OWN03",start_idempotent())
    CASE("OWN04",reopen_before_reap())
    CASE("OWN05",repeat_cycles())
    CASE("OWN06",stop_with_pending(EV_WAIT,false))
    CASE("OWN07",stop_with_pending(EV_RENDER,false))
    CASE("OWN08",stop_with_pending(EV_WRITE,false))
    CASE("OWN09",stop_with_pending(EV_CLOSE,false))
    CASE("OWN10",stop_with_pending(EV_WRITE,true))
    CASE("OWN11",close_failure())
    CASE("OWN12",reopen_failure(false))
    CASE("OWN13",reopen_failure(true))
    CASE("OWN14",reopen_new_callback())
    CASE("OWN15",fault_delay_timeout())
    CASE("OWN16",ack_on_deadline())
    CASE("WR01",write_failure(false,false))
    CASE("WR02",write_failure(true,false))
    CASE("WR03",write_failure(false,true))
    CASE("WR04",write_failure(true,true))
    CASE("WR05",stop_error_during_write())
    CASE("WR06",high_rate_fallback())
    CASE("PCM01",pcm_edges())
    CASE("PCM02",pcm_underrun())
    CASE("PCM03",pcm_at_odd_rate())
    CASE("PCM04",pcm_differential())
    CASE("CTRL01",concurrent_controls())
    CASE("NVS01",nvs_default())
    CASE("NVS02",nvs_restore())
    CASE("NVS03",nvs_bad_volume())
    CASE("NVS04",nvs_partial(true))
    CASE("NVS05",nvs_partial(false))
    CASE("NVS06",nvs_save_failure(1))
    CASE("NVS07",nvs_save_failure(2))
    CASE("NVS08",nvs_save_failure(3))
    CASE("NVS09",nvs_save_failure(4))
    fprintf(stderr,"Unknown case: %s\n",argv[1]);return 2;
passed:
    done();
    printf("PASS %s\n",argv[1]);
    return 0;
}
'''

STUBS = {'bsp/esp32_p4_platform.h': '#include "mock.h"\n', 'esp_codec_dev.h': '#include "mock.h"\n', 'esp_log.h': '#include "mock.h"\n', 'freertos/FreeRTOS.h': '#include "mock.h"\n', 'freertos/task.h': '#include "mock.h"\n', 'mock.h': '#pragma once\n#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\ntypedef int esp_err_t;\n#define ESP_OK 0\ntypedef uint32_t TickType_t;\ntypedef int BaseType_t;\ntypedef unsigned UBaseType_t;\nstruct mock_task;\ntypedef struct mock_task *TaskHandle_t;\n#define pdTRUE 1\n#define pdPASS 1\n#define portMAX_DELAY UINT32_MAX\n#ifndef configTICK_RATE_HZ\n#define configTICK_RATE_HZ 1000\n#endif\n#define pdMS_TO_TICKS(x) ((TickType_t)((uint64_t)(x) * configTICK_RATE_HZ / 1000))\ntypedef void (*TaskFunction_t)(void *);\ntypedef void *esp_codec_dev_handle_t;\ntypedef struct {\n    uint8_t bits_per_sample, channel;\n    uint16_t channel_mask;\n    uint32_t sample_rate;\n    int mclk_multiple;\n} esp_codec_dev_sample_info_t;\n#define ESP_CODEC_DEV_OK 0\ntypedef struct mock_i2s_config i2s_std_config_t;\ntypedef uint32_t nvs_handle_t;\ntypedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;\nconst char *esp_err_to_name(esp_err_t e);\nvoid mock_log(const char *tag, const char *fmt, ...);\n#define ESP_LOGE(tag,...) mock_log(tag,__VA_ARGS__)\n#define ESP_LOGW(tag,...) mock_log(tag,__VA_ARGS__)\n#define ESP_LOGI(tag,...) mock_log(tag,__VA_ARGS__)\nesp_err_t bsp_i2c_init(void);\nesp_err_t bsp_audio_init(const i2s_std_config_t *cfg);\nesp_codec_dev_handle_t bsp_audio_codec_speaker_init(void);\nint esp_codec_dev_open(esp_codec_dev_handle_t codec, esp_codec_dev_sample_info_t *fs);\nint esp_codec_dev_set_out_vol(esp_codec_dev_handle_t codec,int vol);\nint esp_codec_dev_write(esp_codec_dev_handle_t codec,void *buf,int len);\nint esp_codec_dev_close(esp_codec_dev_handle_t codec);\nBaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn,const char *name,uint32_t stack,\n                                  void *arg,UBaseType_t prio,TaskHandle_t *out,BaseType_t core);\nBaseType_t xTaskNotifyGive(TaskHandle_t task);\nuint32_t ulTaskNotifyTake(BaseType_t clear,TickType_t ticks);\nTickType_t xTaskGetTickCount(void);\nvoid vTaskDelay(TickType_t ticks);\nvoid vTaskDelete(TaskHandle_t task);\nesp_err_t nvs_open(const char *ns,nvs_open_mode_t mode,nvs_handle_t *out);\nesp_err_t nvs_get_u8(nvs_handle_t h,const char *key,uint8_t *out);\nesp_err_t nvs_set_u8(nvs_handle_t h,const char *key,uint8_t v);\nesp_err_t nvs_commit(nvs_handle_t h);\nvoid nvs_close(nvs_handle_t h);\n', 'nvs.h': '#include "mock.h"\n'}

def run_profiles(tree, test_dir, compiler):
    print("===== HARNESS NATIVO (FUENTES REALES) =====", flush=True)
    (test_dir / "harness.c").write_text(HARNESS)
    stub_dir = test_dir / "stubs"
    for name, contents in STUBS.items():
        p = stub_dir / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(contents)
    print(f"HARNESS_SHA256={file_hash(test_dir/'harness.c')}", flush=True)
    print(f"SPEAKER_SHA256={file_hash(tree/FILES[0])}", flush=True)
    print(subprocess.check_output([compiler, "--version"], text=True).splitlines()[0], flush=True)

    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
    total = 0
    for hz in (100, 1000):
        exe = test_dir / f"ownership-{hz}"
        print(f"===== PROFILE {hz} Hz / ASAN+UBSAN =====", flush=True)
        cmd = [
            compiler, "-std=c11", "-O1", "-g3", "-Wall", "-Wextra", "-Werror",
            "-pthread", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
            f"-DconfigTICK_RATE_HZ={hz}",
            "-I", str(stub_dir), "-I", str(tree/"components/emu/include"),
            "-I", str(tree/"components/emu"),
            str(test_dir/"harness.c"), "-o", str(exe),
        ]
        subprocess.run(cmd, check=True, timeout=90)
        passed = 0
        for cid, label in CASES:
            result = subprocess.run([str(exe),cid], env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=20)
            if result.returncode or result.stdout.strip() != f"PASS {cid}":
                print(result.stdout, end="", flush=True)
                raise RuntimeError(f"FAIL {hz} Hz / {cid}: {label} (exit={result.returncode})")
            print(f"PASS {cid} {label}", flush=True)
            passed += 1
        check(passed == len(CASES), "Incomplete test profile")
        print(f"PROFILE_{hz}_PASSED={passed}/{len(CASES)}", flush=True)
        total += passed
    return total

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo",type=Path,default=Path(__file__).resolve().parents[1])
    parser.add_argument("--cc",default=os.environ.get("CC","gcc"))
    args=parser.parse_args()
    tree=args.repo.resolve(strict=True)
    before=tuple(file_hash(tree/p) for p in FILES)
    compiler=shutil.which(args.cc)
    check(compiler,f"Native compiler not found: {args.cc}")
    with tempfile.TemporaryDirectory(prefix="waveshare-es8311-") as tmp:
        try:
            total=run_profiles(tree,Path(tmp),compiler)
            check(total==90 and len(CASES)==45,"Incomplete ownership test matrix")
        finally:
            check(tuple(file_hash(tree/p) for p in FILES)==before,
                  "Audio source changed during test")
    print("TESTS_PASSED=90/90",flush=True)
    print("WAVESHARE_AUDIO_OWNERSHIP_TESTS_OK",flush=True)
    return 0

if __name__=="__main__":
    try:sys.exit(main())
    except (RuntimeError,OSError,subprocess.SubprocessError) as exc:
        print(f"ERROR: {exc}",file=sys.stderr,flush=True)
        sys.exit(1)

/* This module is used to test the server post keyspace jobs API.
 *
 * -----------------------------------------------------------------------------
 *
 * Copyright (c) 2020, Meir Shpilraien <meir at redislabs dot com>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/* This module allow to verify 'ValkeyModule_AddPostNotificationJob' by registering to 3
 * key space event:
 * * STRINGS - the module register to all strings notifications and set post notification job
 *             that increase a counter indicating how many times the string key was changed.
 *             In addition, it increase another counter that counts the total changes that
 *             was made on all strings keys.
 * * EXPIRED - the module register to expired event and set post notification job that that
 *             counts the total number of expired events.
 * * EVICTED - the module register to evicted event and set post notification job that that
 *             counts the total number of evicted events.
 *
 * In addition, the module register a new command, 'postnotification.async_set', that performs a set
 * command from a background thread. This allows to check the 'ValkeyModule_AddPostNotificationJob' on
 * notifications that was triggered on a background thread. */

#define _BSD_SOURCE
#define _DEFAULT_SOURCE /* For usleep */

#include "valkeymodule.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>

static void KeySpace_PostNotificationStringFreePD(void *pd) {
    ValkeyModule_FreeString(NULL, pd);
}

static void KeySpace_PostNotificationReadKey(ValkeyModuleCtx *ctx, void *pd) {
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "get", "!s", pd);
    ValkeyModule_FreeCallReply(rep);
}

static void KeySpace_PostNotificationString(ValkeyModuleCtx *ctx, void *pd) {
    VALKEYMODULE_NOT_USED(ctx);
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "incr", "!s", pd);
    ValkeyModule_FreeCallReply(rep);
}

static int KeySpace_NotificationExpired(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key){
    VALKEYMODULE_NOT_USED(type);
    VALKEYMODULE_NOT_USED(event);
    VALKEYMODULE_NOT_USED(key);

    ValkeyModuleString *new_key = ValkeyModule_CreateString(NULL, "expired", 7);
    int res = ValkeyModule_AddPostNotificationJob(ctx, KeySpace_PostNotificationString, new_key, KeySpace_PostNotificationStringFreePD);
    if (res == VALKEYMODULE_ERR) KeySpace_PostNotificationStringFreePD(new_key);
    return VALKEYMODULE_OK;
}

static int KeySpace_NotificationEvicted(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key){
    VALKEYMODULE_NOT_USED(type);
    VALKEYMODULE_NOT_USED(event);
    VALKEYMODULE_NOT_USED(key);

    const char *key_str = ValkeyModule_StringPtrLen(key, NULL);

    if (strncmp(key_str, "evicted", 7) == 0) {
        return VALKEYMODULE_OK; /* do not count the evicted key */
    }

    if (strncmp(key_str, "before_evicted", 14) == 0) {
        return VALKEYMODULE_OK; /* do not count the before_evicted key */
    }

    ValkeyModuleString *new_key = ValkeyModule_CreateString(NULL, "evicted", 7);
    int res = ValkeyModule_AddPostNotificationJob(ctx, KeySpace_PostNotificationString, new_key, KeySpace_PostNotificationStringFreePD);
    if (res == VALKEYMODULE_ERR) KeySpace_PostNotificationStringFreePD(new_key);
    return VALKEYMODULE_OK;
}

static int KeySpace_NotificationString(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key){
    VALKEYMODULE_NOT_USED(ctx);
    VALKEYMODULE_NOT_USED(type);
    VALKEYMODULE_NOT_USED(event);

    const char *key_str = ValkeyModule_StringPtrLen(key, NULL);

    if (strncmp(key_str, "string_", 7) != 0) {
        return VALKEYMODULE_OK;
    }

    if (strcmp(key_str, "string_total") == 0) {
        return VALKEYMODULE_OK;
    }

    ValkeyModuleString *new_key;
    if (strncmp(key_str, "string_changed{", 15) == 0) {
        new_key = ValkeyModule_CreateString(NULL, "string_total", 12);
    } else {
        new_key = ValkeyModule_CreateStringPrintf(NULL, "string_changed{%s}", key_str);
    }

    int res = ValkeyModule_AddPostNotificationJob(ctx, KeySpace_PostNotificationString, new_key, KeySpace_PostNotificationStringFreePD);
    if (res == VALKEYMODULE_ERR) KeySpace_PostNotificationStringFreePD(new_key);
    return VALKEYMODULE_OK;
}

static int KeySpace_LazyExpireInsidePostNotificationJob(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key){
    VALKEYMODULE_NOT_USED(ctx);
    VALKEYMODULE_NOT_USED(type);
    VALKEYMODULE_NOT_USED(event);

    const char *key_str = ValkeyModule_StringPtrLen(key, NULL);

    if (strncmp(key_str, "read_", 5) != 0) {
        return VALKEYMODULE_OK;
    }

    ValkeyModuleString *new_key = ValkeyModule_CreateString(NULL, key_str + 5, strlen(key_str) - 5);;
    int res = ValkeyModule_AddPostNotificationJob(ctx, KeySpace_PostNotificationReadKey, new_key, KeySpace_PostNotificationStringFreePD);
    if (res == VALKEYMODULE_ERR) KeySpace_PostNotificationStringFreePD(new_key);
    return VALKEYMODULE_OK;
}

static void KeySpace_PostNotificationDelKey(ValkeyModuleCtx *ctx, void *pd) {
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "del", "!s", pd);
    ValkeyModule_FreeCallReply(rep);
}

static void KeySpace_PostNotificationReplaceKey(ValkeyModuleCtx *ctx, void *pd) {
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "set", "!sc", pd, "replaced");
    ValkeyModule_FreeCallReply(rep);
}

static void KeySpace_PostNotificationReplaceKeyRaw(ValkeyModuleCtx *ctx, void *pd) {
    /* Format "c" passes a C string, so a long value is stored as a raw string. SET then swaps
     * the value inside the existing robj, which changes the key type in place. */
    char big[200];
    memset(big, 'x', 199);
    big[199] = '\0';
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "set", "!sc", pd, big);
    ValkeyModule_FreeCallReply(rep);
}

/* Deletes the fixed key "xdel_victim", another hash that the active expire pass may hold. */
static void KeySpace_PostNotificationDelVictim(ValkeyModuleCtx *ctx, void *pd) {
    VALKEYMODULE_NOT_USED(pd);
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "del", "!c", "xdel_victim");
    ValkeyModule_FreeCallReply(rep);
}

/* Replaces the hash with a new volatile hash of the same key. It runs once: "xrep_done"
 * guards against the "hexpired" event of the new field. */
static void KeySpace_PostNotificationReplaceHash(ValkeyModuleCtx *ctx, void *pd) {
    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "exists", "c", "xrep_done");
    long long done = ValkeyModule_CallReplyInteger(rep);
    ValkeyModule_FreeCallReply(rep);
    if (done) return;

    rep = ValkeyModule_Call(ctx, "set", "!cc", "xrep_done", "1");
    ValkeyModule_FreeCallReply(rep);
    rep = ValkeyModule_Call(ctx, "del", "!s", pd);
    ValkeyModule_FreeCallReply(rep);
    rep = ValkeyModule_Call(ctx, "hset", "!scc", pd, "keep", "k");
    ValkeyModule_FreeCallReply(rep);
    rep = ValkeyModule_Call(ctx, "hset", "!scc", pd, "newf", "v");
    ValkeyModule_FreeCallReply(rep);
    rep = ValkeyModule_Call(ctx, "hpexpire", "!scccc", pd, "1000", "FIELDS", "1", "newf");
    ValkeyModule_FreeCallReply(rep);
}

static void KeySpace_PostNotificationFlushAll(ValkeyModuleCtx *ctx, void *pd) {
    VALKEYMODULE_NOT_USED(pd);
    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "flushall", "!c", "sync");
    ValkeyModule_FreeCallReply(rep);
}

static void KeySpace_PostNotificationFlushAllAsync(ValkeyModuleCtx *ctx, void *pd) {
    VALKEYMODULE_NOT_USED(pd);
    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "flushall", "!c", "async");
    ValkeyModule_FreeCallReply(rep);
}

/* One-shot actions armed by "postnotif.action <trigger-key> <swapdb|hset> [<target-key>]". When the "hexpired"
 * post job of the trigger key runs, the action is performed once and cleared. */
#define POSTNOTIF_MAX_ACTIONS 8
#define POSTNOTIF_KEY_MAX 128
typedef struct {
    int used;
    int swapdb; /* 1: SWAPDB 0 9, 0: HSET <target> f_post v_post. */
    char trigger[POSTNOTIF_KEY_MAX];
    char target[POSTNOTIF_KEY_MAX];
} PostNotifAction;
static PostNotifAction postnotif_actions[POSTNOTIF_MAX_ACTIONS];

static PostNotifAction *PostNotifFindAction(const char *key) {
    for (int i = 0; i < POSTNOTIF_MAX_ACTIONS; i++) {
        if (postnotif_actions[i].used && strcmp(postnotif_actions[i].trigger, key) == 0) return &postnotif_actions[i];
    }
    return NULL;
}

static void KeySpace_PostNotificationAction(ValkeyModuleCtx *ctx, void *pd) {
    PostNotifAction *a = PostNotifFindAction(ValkeyModule_StringPtrLen(pd, NULL));
    if (!a) return;
    PostNotifAction act = *a;
    a->used = 0; /* Clear first: the action itself can fire further hexpired events. */
    ValkeyModuleCallReply *rep;
    if (act.swapdb) {
        rep = ValkeyModule_Call(ctx, "SWAPDB", "!cc", "0", "9");
    } else {
        rep = ValkeyModule_Call(ctx, "HSET", "!ccc", act.target, "f_post", "v_post");
    }
    ValkeyModule_FreeCallReply(rep);
}

static int PostNotifActionCommand(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3 && argc != 4) return ValkeyModule_WrongArity(ctx);
    size_t tl, al, gl = 0;
    const char *trigger = ValkeyModule_StringPtrLen(argv[1], &tl);
    const char *action = ValkeyModule_StringPtrLen(argv[2], &al);
    const char *target = argc == 4 ? ValkeyModule_StringPtrLen(argv[3], &gl) : trigger;
    if (argc == 3) gl = tl;
    int swapdb = 0;
    if (al == 6 && !strcasecmp(action, "swapdb")) swapdb = 1;
    else if (!(al == 4 && !strcasecmp(action, "hset"))) return ValkeyModule_ReplyWithError(ctx, "ERR unknown action");
    if (tl >= POSTNOTIF_KEY_MAX || gl >= POSTNOTIF_KEY_MAX) return ValkeyModule_ReplyWithError(ctx, "ERR key too long");
    PostNotifAction *a = PostNotifFindAction(trigger);
    for (int i = 0; !a && i < POSTNOTIF_MAX_ACTIONS; i++) {
        if (!postnotif_actions[i].used) a = &postnotif_actions[i];
    }
    if (!a) return ValkeyModule_ReplyWithError(ctx, "ERR too many actions");
    a->used = 1;
    a->swapdb = swapdb;
    memcpy(a->trigger, trigger, tl + 1);
    memcpy(a->target, target, gl + 1);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* On hexpired for a "hexpired_del_", "hexpired_set_", "hexpired_raw_", "hexpired_xdel_",
 * "hexpired_xrep_", "hexpired_flush_" or "hexpired_flusha_" key, add a post notification job that
 * deletes the key, replaces it with a string, deletes another key, replaces it with a new volatile
 * hash, or runs FLUSHALL SYNC or ASYNC, while the hash fields are being reclaimed. */
static int KeySpace_NotificationHashFieldExpired(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key){
    VALKEYMODULE_NOT_USED(type);

    if (strcmp(event, "hexpired") != 0) {
        return VALKEYMODULE_OK;
    }

    const char *key_str = ValkeyModule_StringPtrLen(key, NULL);
    ValkeyModulePostNotificationJobFunc job;
    if (PostNotifFindAction(key_str)) {
        job = KeySpace_PostNotificationAction;
    } else if (strncmp(key_str, "hexpired_del_", 13) == 0) {
        job = KeySpace_PostNotificationDelKey;
    } else if (strncmp(key_str, "hexpired_set_", 13) == 0) {
        job = KeySpace_PostNotificationReplaceKey;
    } else if (strncmp(key_str, "hexpired_raw_", 13) == 0) {
        job = KeySpace_PostNotificationReplaceKeyRaw;
    } else if (strncmp(key_str, "hexpired_xdel_", 14) == 0) {
        job = KeySpace_PostNotificationDelVictim;
    } else if (strncmp(key_str, "hexpired_xrep_", 14) == 0) {
        job = KeySpace_PostNotificationReplaceHash;
    } else if (strncmp(key_str, "hexpired_flush_", 15) == 0) {
        job = KeySpace_PostNotificationFlushAll;
    } else if (strncmp(key_str, "hexpired_flusha_", 16) == 0) {
        job = KeySpace_PostNotificationFlushAllAsync;
    } else {
        return VALKEYMODULE_OK;
    }

    ValkeyModuleString *new_key = ValkeyModule_CreateStringFromString(NULL, key);
    int res = ValkeyModule_AddPostNotificationJob(ctx, job, new_key, KeySpace_PostNotificationStringFreePD);
    if (res == VALKEYMODULE_ERR) KeySpace_PostNotificationStringFreePD(new_key);
    return VALKEYMODULE_OK;
}

static int KeySpace_NestedNotification(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key){
    VALKEYMODULE_NOT_USED(ctx);
    VALKEYMODULE_NOT_USED(type);
    VALKEYMODULE_NOT_USED(event);

    const char *key_str = ValkeyModule_StringPtrLen(key, NULL);

    if (strncmp(key_str, "write_sync_", 11) != 0) {
        return VALKEYMODULE_OK;
    }

    /* This test was only meant to check VALKEYMODULE_OPTIONS_ALLOW_NESTED_KEYSPACE_NOTIFICATIONS.
     * In general it is wrong and discourage to perform any writes inside a notification callback.  */
    ValkeyModuleString *new_key = ValkeyModule_CreateString(NULL, key_str + 11, strlen(key_str) - 11);;
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "set", "!sc", new_key, "1");
    ValkeyModule_FreeCallReply(rep);
    ValkeyModule_FreeString(NULL, new_key);
    return VALKEYMODULE_OK;
}

static void *KeySpace_PostNotificationsAsyncSetInner(void *arg) {
    ValkeyModuleBlockedClient *bc = arg;
    ValkeyModuleCtx *ctx = ValkeyModule_GetThreadSafeContext(bc);
    ValkeyModule_ThreadSafeContextLock(ctx);
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "set", "!cc", "string_x", "1");
    ValkeyModule_ThreadSafeContextUnlock(ctx);
    ValkeyModule_ReplyWithCallReply(ctx, rep);
    ValkeyModule_FreeCallReply(rep);

    ValkeyModule_UnblockClient(bc, NULL);
    ValkeyModule_FreeThreadSafeContext(ctx);
    return NULL;
}

static int KeySpace_PostNotificationsAsyncSet(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    if (argc != 1)
        return ValkeyModule_WrongArity(ctx);

    pthread_t tid;
    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx,NULL,NULL,NULL,0);

    if (pthread_create(&tid,NULL,KeySpace_PostNotificationsAsyncSetInner,bc) != 0) {
        ValkeyModule_AbortBlock(bc);
        return ValkeyModule_ReplyWithError(ctx,"-ERR Can't start thread");
    }
    return VALKEYMODULE_OK;
}

typedef struct KeySpace_EventPostNotificationCtx {
    ValkeyModuleString *triggered_on;
    ValkeyModuleString *new_key;
} KeySpace_EventPostNotificationCtx;

static void KeySpace_ServerEventPostNotificationFree(void *pd) {
    KeySpace_EventPostNotificationCtx *pn_ctx = pd;
    ValkeyModule_FreeString(NULL, pn_ctx->new_key);
    ValkeyModule_FreeString(NULL, pn_ctx->triggered_on);
    ValkeyModule_Free(pn_ctx);
}

static void KeySpace_ServerEventPostNotification(ValkeyModuleCtx *ctx, void *pd) {
    VALKEYMODULE_NOT_USED(ctx);
    KeySpace_EventPostNotificationCtx *pn_ctx = pd;
    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "lpush", "!ss", pn_ctx->new_key, pn_ctx->triggered_on);
    ValkeyModule_FreeCallReply(rep);
}

static void KeySpace_ServerEventCallback(ValkeyModuleCtx *ctx, ValkeyModuleEvent eid, uint64_t subevent, void *data) {
    VALKEYMODULE_NOT_USED(eid);
    VALKEYMODULE_NOT_USED(data);
    if (subevent > 3) {
        ValkeyModule_Log(ctx, "warning", "Got an unexpected subevent '%llu'", (unsigned long long)subevent);
        return;
    }
    static const char* events[] = {
            "before_deleted",
            "before_expired",
            "before_evicted",
            "before_overwritten",
    };

    const ValkeyModuleString *key_name = ValkeyModule_GetKeyNameFromModuleKey(((ValkeyModuleKeyInfo*)data)->key);
    const char *key_str = ValkeyModule_StringPtrLen(key_name, NULL);

    for (int i = 0 ; i < 4 ; ++i) {
        const char *event = events[i];
        if (strncmp(key_str, event , strlen(event)) == 0) {
            return; /* don't log any event on our tracking keys */
        }
    }

    KeySpace_EventPostNotificationCtx *pn_ctx = ValkeyModule_Alloc(sizeof(*pn_ctx));
    pn_ctx->triggered_on = ValkeyModule_HoldString(NULL, (ValkeyModuleString*)key_name);
    pn_ctx->new_key = ValkeyModule_CreateString(NULL, events[subevent], strlen(events[subevent]));
    int res = ValkeyModule_AddPostNotificationJob(ctx, KeySpace_ServerEventPostNotification, pn_ctx, KeySpace_ServerEventPostNotificationFree);
    if (res == VALKEYMODULE_ERR) KeySpace_ServerEventPostNotificationFree(pn_ctx);
}

/* This function must be present on each module. It is used in order to
 * register the commands into the server. */
int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);

    if (ValkeyModule_Init(ctx,"postnotifications",1,VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR){
        return VALKEYMODULE_ERR;
    }

    if (!(ValkeyModule_GetModuleOptionsAll() & VALKEYMODULE_OPTIONS_ALLOW_NESTED_KEYSPACE_NOTIFICATIONS)) {
        return VALKEYMODULE_ERR;
    }

    int with_key_events = 0;
    int options = VALKEYMODULE_OPTIONS_ALLOW_NESTED_KEYSPACE_NOTIFICATIONS;
    if (argc >= 1) {
        const char *arg = ValkeyModule_StringPtrLen(argv[0], 0);
        if (strcmp(arg, "with_key_events") == 0) {
            with_key_events = 1;
        } else if (strcmp(arg, "handle-forkless") == 0) {
            /* Lets the server use forkless saves with this module loaded. */
            options |= VALKEYMODULE_OPTIONS_HANDLE_FORKLESS;
        }
    }

    ValkeyModule_SetModuleOptions(ctx, options);

    if(ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_STRING, KeySpace_NotificationString) != VALKEYMODULE_OK){
        return VALKEYMODULE_ERR;
    }

    if(ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_STRING, KeySpace_LazyExpireInsidePostNotificationJob) != VALKEYMODULE_OK){
        return VALKEYMODULE_ERR;
    }

    if(ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_STRING, KeySpace_NestedNotification) != VALKEYMODULE_OK){
        return VALKEYMODULE_ERR;
    }

    if(ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_EXPIRED, KeySpace_NotificationExpired) != VALKEYMODULE_OK){
        return VALKEYMODULE_ERR;
    }

    if(ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_EVICTED, KeySpace_NotificationEvicted) != VALKEYMODULE_OK){
        return VALKEYMODULE_ERR;
    }

    if(ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_EXPIRED, KeySpace_NotificationHashFieldExpired) != VALKEYMODULE_OK){
        return VALKEYMODULE_ERR;
    }

    if (with_key_events) {
        if(ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Key, KeySpace_ServerEventCallback) != VALKEYMODULE_OK){
            return VALKEYMODULE_ERR;
        }
    }

    if (ValkeyModule_CreateCommand(ctx, "postnotification.async_set", KeySpace_PostNotificationsAsyncSet,
                                      "write", 0, 0, 0) == VALKEYMODULE_ERR){
        return VALKEYMODULE_ERR;
    }

    if (ValkeyModule_CreateCommand(ctx, "postnotif.action", PostNotifActionCommand, "write", 0, 0, 0) ==
        VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }

    return VALKEYMODULE_OK;
}

int ValkeyModule_OnUnload(ValkeyModuleCtx *ctx) {
    VALKEYMODULE_NOT_USED(ctx);
    return VALKEYMODULE_OK;
}

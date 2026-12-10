#include "shim.h"

#include <pjsua-lib/pjsua.h>
#include <stdio.h>
#include <string.h>

#if defined(_MSC_VER)
#  define SP_TLS __declspec(thread)
#else
#  define SP_TLS __thread
#endif

static sp_event_cb g_cb;
static void *g_user;
static pjsua_acc_id g_acc = PJSUA_INVALID_ID;
static pjsua_transport_id g_tp_udp = PJSUA_INVALID_ID;
static pjsua_transport_id g_tp_tcp = PJSUA_INVALID_ID;
static pjsua_transport_id g_tp_tls = PJSUA_INVALID_ID;
static char g_server[256];
static int g_port;
static char g_transport[8];
static pj_bool_t g_muted[PJSUA_MAX_CALLS];
static pj_bool_t g_started;
static unsigned g_clock_rate;
static pj_pool_t *g_pool;
static pjmedia_port *g_ring_port;
static pjsua_conf_port_id g_ring_slot = PJSUA_INVALID_ID;
static volatile int g_dnd;
static char g_forward[512]; /* full URI, empty when off */
/* The microphone and speaker the user picked, or -1 for the system default. */
static int g_cap_choice = -1;
static int g_play_choice = -1;
static pj_bool_t g_null_audio;
/* The number each BLF buddy watches, indexed by buddy id. */
static char g_watch[PJSUA_MAX_BUDDIES][64];
/* Address the registrar answered our last successful REGISTER from. Only
 * INVITEs arriving from there may ask to be auto-answered. */
static char g_registrar_addr[PJ_INET6_ADDRSTRLEN + 10];
/* Our own registration retry (see schedule_reg_retry). Bumping the generation
 * invalidates a retry that is already scheduled. */
static volatile int g_reg_gen;
static int g_reg_attempts;

static void build_uri(const char *dest, char *uri, size_t len);

static void emit(int type, int call_id, int code, const char *text, const char *remote)
{
    sp_event ev;
    if (!g_cb)
        return;
    ev.type = type;
    ev.call_id = call_id;
    ev.code = code;
    ev.text = text ? text : "";
    ev.remote = remote ? remote : "";
    g_cb(&ev, g_user);
}

/* Threads created outside pjsip (the Rust/Tauri command threads) must be
 * registered with pjlib before they call into pjsua. */
static void ensure_thread(void)
{
    static SP_TLS pj_thread_desc desc;
    static SP_TLS pj_thread_t *thread;
    if (!pj_thread_is_registered())
        pj_thread_register("sp-ext", desc, &thread);
}

static pj_bool_t valid_call(int call_id)
{
    return call_id >= 0 && call_id < (int)PJSUA_MAX_CALLS &&
           pjsua_call_is_active(call_id);
}

static void on_log(int level, const char *data, int len)
{
    char buf[1024];
    PJ_UNUSED_ARG(level);
    if (len >= (int)sizeof(buf))
        len = sizeof(buf) - 1;
    memcpy(buf, data, len);
    /* Drop the trailing newline pjlib adds. */
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        len--;
    buf[len] = '\0';
    emit(SP_EV_LOG, -1, level, buf, NULL);
}

/* pjsua only retries a failed registration itself for 408, 480, 5xx gateway
 * and timeout codes and 6xx. Anything else leaves the account unregistered
 * for good, including the 400 pjsip reports when the periodic re-REGISTER
 * can't even be sent (network gone after sleep/wake or a Wi-Fi switch) and a
 * 403 from FreeSWITCH. */
static pj_bool_t pjsua_retries(int code)
{
    return code == 408 || code == 480 || code == 500 || code == 502 ||
           code == 503 || code == 504 || code / 100 == 6;
}

static void reg_retry_cb(void *user_data);

/* Wrong credentials get one try every five minutes, so a bad password doesn't
 * get the phone banned by the PBX's fail2ban. Everything else backs off
 * 5s, 15s, 30s, then every minute, with a little jitter. */
static void schedule_reg_retry(int code)
{
    static const unsigned backoff[] = { 5, 15, 30, 60 };
    unsigned sec, ms;
    int gen;
    if (code == 401 || code == 403 || code == 404 || code == 407)
        sec = 300;
    else
        sec = backoff[g_reg_attempts < 3 ? g_reg_attempts : 3];
    if (g_reg_attempts < 1000)
        g_reg_attempts++;
    ms = sec * 1000 + (unsigned)(pj_rand() % 3000);
    gen = ++g_reg_gen;
    PJ_LOG(3, ("shim", "Registration failed (%d), retrying in %u.%us",
               code, ms / 1000, (ms % 1000) / 100));
    pjsua_schedule_timer2(&reg_retry_cb, (void *)(pj_ssize_t)gen, ms);
}

static void reg_retry_cb(void *user_data)
{
    pjsua_acc_info ai;
    pjsua_acc_id acc = g_acc;
    pj_status_t status;
    if ((int)(pj_ssize_t)user_data != g_reg_gen || acc == PJSUA_INVALID_ID ||
        !pjsua_acc_is_valid(acc))
        return;
    if (pjsua_acc_get_info(acc, &ai) == PJ_SUCCESS &&
        ai.status / 100 == 2 && ai.expires > 0)
        return;
    status = pjsua_acc_set_registration(acc, PJ_TRUE);
    /* A REGISTER that can't be sent at all reports no result, so keep the
     * retries going from here. */
    if (status != PJ_SUCCESS && (int)(pj_ssize_t)user_data == g_reg_gen)
        schedule_reg_retry(400);
}

static void on_reg_state2(pjsua_acc_id acc_id, pjsua_reg_info *info)
{
    pjsua_acc_info ai;
    char reason[128];
    if (pjsua_acc_get_info(acc_id, &ai) != PJ_SUCCESS)
        return;
    if (info->renew && acc_id == g_acc) {
        int code = info->cbparam ? info->cbparam->code : (int)ai.status;
        pj_bool_t failed = ai.status / 100 != 2 ||
            (info->cbparam && info->cbparam->status != PJ_SUCCESS);
        if (!failed) {
            g_reg_attempts = 0;
            g_reg_gen++;
        } else if (!pjsua_retries(code)) {
            schedule_reg_retry(code);
        }
    }
    snprintf(reason, sizeof(reason), "%.*s",
             (int)ai.status_text.slen, ai.status_text.ptr);
    if (info->renew && ai.status / 100 == 2 && info->cbparam &&
        info->cbparam->rdata)
        snprintf(g_registrar_addr, sizeof(g_registrar_addr), "%s",
                 info->cbparam->rdata->pkt_info.src_name);
    else if (!info->renew)
        g_registrar_addr[0] = '\0';
    emit(SP_EV_REG, info->renew && ai.status / 100 == 2 ? 1 : 0,
         ai.status, reason, NULL);
}

static const char *state_name(pjsip_inv_state s)
{
    switch (s) {
    case PJSIP_INV_STATE_CALLING:      return "calling";
    case PJSIP_INV_STATE_INCOMING:     return "incoming";
    case PJSIP_INV_STATE_EARLY:        return "ringing";
    case PJSIP_INV_STATE_CONNECTING:   return "connecting";
    case PJSIP_INV_STATE_CONFIRMED:    return "confirmed";
    case PJSIP_INV_STATE_DISCONNECTED: return "disconnected";
    default:                           return "idle";
    }
}

/* True when the INVITE asks to be auto-answered: intercom/paging calls carry
 * "Call-Info: ...;answer-after=0" or an Alert-Info naming auto-answer.
 * Honoured only when the INVITE came from our registrar: anyone else who can
 * reach the phone could otherwise switch on its microphone with one header. */
static pj_bool_t wants_auto_answer(pjsip_rx_data *rdata)
{
    pjsip_msg *msg = rdata ? rdata->msg_info.msg : NULL;
    pjsip_hdr *h;
    char buf[512];
    int len, i;
    if (!msg || !g_registrar_addr[0] ||
        strcmp(rdata->pkt_info.src_name, g_registrar_addr) != 0)
        return PJ_FALSE;
    for (h = msg->hdr.next; h != &msg->hdr; h = h->next) {
        pj_bool_t call_info = pj_stricmp2(&h->name, "Call-Info") == 0;
        if (!call_info && pj_stricmp2(&h->name, "Alert-Info") != 0)
            continue;
        len = pjsip_hdr_print_on(h, buf, sizeof(buf) - 1);
        if (len <= 0)
            continue;
        buf[len] = '\0';
        for (i = 0; i < len; i++)
            buf[i] = (char)pj_tolower(buf[i]);
        if (call_info && strstr(buf, "answer-after"))
            return PJ_TRUE;
        if (!call_info && (strstr(buf, "auto") || strstr(buf, "intercom") ||
                           strstr(buf, "ring answer")))
            return PJ_TRUE;
    }
    return PJ_FALSE;
}

/* Sends a 302 to the forwarding target. */
static void redirect_call(pjsua_call_id call_id)
{
    pjsua_msg_data md;
    pj_str_t name = pj_str("Contact");
    char value[600];
    pj_str_t v;
    pj_pool_t *pool = pjsua_pool_create("fwd", 512, 512);
    if (!pool) {
        pjsua_call_hangup(call_id, 486, NULL, NULL);
        return;
    }
    snprintf(value, sizeof(value), "<%s>", g_forward);
    v = pj_str(value);
    pjsua_msg_data_init(&md);
    pj_list_push_back(&md.hdr_list,
                      pjsip_generic_string_hdr_create(pool, &name, &v));
    pjsua_call_hangup(call_id, 302, NULL, &md);
    pj_pool_release(pool);
}

static void on_incoming_call(pjsua_acc_id acc_id, pjsua_call_id call_id,
                             pjsip_rx_data *rdata)
{
    pjsua_call_info ci;
    char remote[256];
    PJ_UNUSED_ARG(acc_id);
    g_muted[call_id] = PJ_FALSE;
    pjsua_call_get_info(call_id, &ci);
    snprintf(remote, sizeof(remote), "%.*s",
             (int)ci.remote_info.slen, ci.remote_info.ptr);
    if (g_forward[0]) {
        redirect_call(call_id);
        emit(SP_EV_REJECTED, call_id, 302, "forwarded", remote);
        return;
    }
    if (g_dnd) {
        pjsua_call_hangup(call_id, 486, NULL, NULL);
        emit(SP_EV_REJECTED, call_id, 486, "dnd", remote);
        return;
    }
    pjsua_call_answer(call_id, 180, NULL, NULL);
    emit(SP_EV_INCOMING, call_id, 180,
         wants_auto_answer(rdata) ? "intercom" : "incoming", remote);
}

/* BLF: map the dialog-info for a watched extension to a simple state. */
static void on_buddy_dlg_event_state(pjsua_buddy_id id)
{
    pjsua_buddy_dlg_event_info info;
    char state[32];
    const char *out = "idle";
    if (id < 0 || id >= (int)PJSUA_MAX_BUDDIES || !g_watch[id][0])
        return;
    if (pjsua_buddy_get_dlg_event_info(id, &info) != PJ_SUCCESS)
        return;
    snprintf(state, sizeof(state), "%.*s",
             (int)info.dialog_state.slen, info.dialog_state.ptr);
    if (info.sub_state == PJSIP_EVSUB_STATE_TERMINATED ||
        info.sub_state == PJSIP_EVSUB_STATE_NULL)
        out = "unknown";
    else if (strcmp(state, "early") == 0 || strcmp(state, "proceeding") == 0 ||
             strcmp(state, "trying") == 0)
        out = "ringing";
    else if (strcmp(state, "confirmed") == 0)
        out = "busy";
    emit(SP_EV_PRESENCE, id, 0, out, g_watch[id]);
}

static void on_call_state(pjsua_call_id call_id, pjsip_event *e)
{
    pjsua_call_info ci;
    char remote[256];
    PJ_UNUSED_ARG(e);
    pjsua_call_get_info(call_id, &ci);
    snprintf(remote, sizeof(remote), "%.*s",
             (int)ci.remote_info.slen, ci.remote_info.ptr);
    emit(SP_EV_CALL_STATE, call_id, ci.last_status, state_name(ci.state), remote);
}

static void connect_audio(pjsua_call_id call_id, pjsua_conf_port_id slot)
{
    pjsua_conf_connect(slot, 0);
    if (!g_muted[call_id])
        pjsua_conf_connect(0, slot);
}

static void on_call_media_state(pjsua_call_id call_id)
{
    pjsua_call_info ci;
    pj_bool_t active;
    pjsua_call_get_info(call_id, &ci);
    active = ci.media_status == PJSUA_CALL_MEDIA_ACTIVE;
    if (active)
        connect_audio(call_id, ci.conf_slot);
    emit(SP_EV_MEDIA, call_id, active ? 1 : 0,
         ci.media_status == PJSUA_CALL_MEDIA_LOCAL_HOLD ? "local_hold" :
         ci.media_status == PJSUA_CALL_MEDIA_REMOTE_HOLD ? "remote_hold" :
         active ? "active" : "none",
         NULL);
}

static void on_call_transfer_status(pjsua_call_id call_id, int st_code,
                                    const pj_str_t *st_text, pj_bool_t final,
                                    pj_bool_t *p_cont)
{
    char text[128];
    snprintf(text, sizeof(text), "%.*s", (int)st_text->slen, st_text->ptr);
    emit(SP_EV_TRANSFER, call_id, st_code, text, final ? "final" : "");
    if (final) {
        *p_cont = PJ_FALSE;
        /* The other side has been connected elsewhere; drop our leg. */
        if (st_code / 100 == 2)
            pjsua_call_hangup(call_id, 0, NULL, NULL);
    }
}

/* Voicemail message-waiting NOTIFY, subscribed or unsolicited. The body is
 * parsed on the Rust side. */
static void on_mwi_info(pjsua_acc_id acc_id, pjsua_mwi_info *mwi_info)
{
    char body[1024];
    pjsip_msg_body *b;
    int len;
    PJ_UNUSED_ARG(acc_id);
    if (!mwi_info->rdata || !mwi_info->rdata->msg_info.msg)
        return;
    b = mwi_info->rdata->msg_info.msg->body;
    if (!b || !b->data || b->len == 0)
        return;
    len = b->len < sizeof(body) - 1 ? (int)b->len : (int)sizeof(body) - 1;
    memcpy(body, b->data, len);
    body[len] = '\0';
    emit(SP_EV_MWI, -1, 0, body, NULL);
}

/* The device to use for a choice of -1 ("system default"). On Linux,
 * pjmedia's own default is simply the first ALSA device that opens, which can
 * be a resampler or JACK plugin rather than the desktop's sound server.
 * ALSA's "default" PCM is what PipeWire and PulseAudio route to the selected
 * microphone and speaker, so prefer it. */
static int resolve_audio_dev(int choice, int input)
{
    if (choice >= 0)
        return choice;
#if defined(__linux__)
    {
        unsigned i, n = pjmedia_aud_dev_count();
        for (i = 0; i < n; i++) {
            pjmedia_aud_dev_info info;
            if (pjmedia_aud_dev_get_info((pjmedia_aud_dev_index)i, &info) != PJ_SUCCESS)
                continue;
            if (strcmp(info.name, "default") == 0 &&
                (input ? info.input_count : info.output_count) > 0)
                return (int)i;
        }
    }
#endif
    return input ? PJMEDIA_AUD_DEFAULT_CAPTURE_DEV : PJMEDIA_AUD_DEFAULT_PLAYBACK_DEV;
}

static pj_status_t apply_audio_devs(void)
{
    pjsua_snd_dev_param p;
    pjsua_snd_dev_param_default(&p);
    p.capture_dev = resolve_audio_dev(g_cap_choice, 1);
    p.playback_dev = resolve_audio_dev(g_play_choice, 0);
    /* Only switch live during a call; otherwise just remember the choice so
     * the microphone isn't opened while the phone is idle. */
    if (pjsua_call_get_count() == 0)
        p.mode |= PJSUA_SND_DEV_NO_IMMEDIATE_OPEN;
    return pjsua_set_snd_dev2(&p);
}

int sp_init(sp_event_cb cb, void *user, int log_level)
{
    pjsua_config cfg;
    pjsua_logging_config log_cfg;
    pjsua_media_config media_cfg;
    pjsua_transport_config tcfg;
    pj_status_t status;

    if (g_started)
        return 0;
    g_cb = cb;
    g_user = user;

    status = pjsua_create();
    if (status != PJ_SUCCESS)
        return status;

    pjsua_config_default(&cfg);
    cfg.cb.on_reg_state2 = &on_reg_state2;
    cfg.cb.on_incoming_call = &on_incoming_call;
    cfg.cb.on_call_state = &on_call_state;
    cfg.cb.on_call_media_state = &on_call_media_state;
    cfg.cb.on_call_transfer_status = &on_call_transfer_status;
    cfg.cb.on_mwi_info = &on_mwi_info;
    cfg.cb.on_buddy_dlg_event_state = &on_buddy_dlg_event_state;
    cfg.enable_unsolicited_mwi = PJ_TRUE;
    cfg.user_agent = pj_str("SIP Softphone");

    pjsua_logging_config_default(&log_cfg);
    log_cfg.level = log_level;
    log_cfg.console_level = log_level; /* pjsua only forwards up to this level to cb */
    log_cfg.cb = &on_log;

    pjsua_media_config_default(&media_cfg);
    media_cfg.ec_tail_len = 200;
#if defined(__APPLE__)
    /* Core Audio's built-in echo canceller (VPIO) ignores the chosen
     * microphone and speaker, so use pjmedia's own canceller instead. */
    media_cfg.ec_options |= PJMEDIA_ECHO_USE_SW_ECHO;
#endif
    g_clock_rate = media_cfg.clock_rate;

    status = pjsua_init(&cfg, &log_cfg, &media_cfg);
    if (status != PJ_SUCCESS)
        goto fail;

    pjsua_transport_config_default(&tcfg);
    tcfg.port = 0; /* any free local port */
    pjsua_transport_create(PJSIP_TRANSPORT_UDP, &tcfg, &g_tp_udp);
    pjsua_transport_create(PJSIP_TRANSPORT_TCP, &tcfg, &g_tp_tcp);
#if defined(PJSIP_HAS_TLS_TRANSPORT) && PJSIP_HAS_TLS_TRANSPORT
    /* pjsip accepts any server certificate unless told otherwise. */
    tcfg.tls_setting.verify_server = PJ_TRUE;
    pjsua_transport_create(PJSIP_TRANSPORT_TLS, &tcfg, &g_tp_tls);
#endif
    if (g_tp_udp == PJSUA_INVALID_ID && g_tp_tcp == PJSUA_INVALID_ID) {
        status = PJ_EINVALIDOP;
        goto fail;
    }

    status = pjsua_start();
    if (status != PJ_SUCCESS)
        goto fail;

    /* No audio hardware at all: keep signalling working instead of failing
     * every call. */
    if (pjmedia_aud_dev_count() == 0)
        pjsua_set_null_snd_dev();
#if defined(__linux__)
    else
        apply_audio_devs();
#endif

    /* Tone generator for the ringer, mixed into the speaker on demand. */
    g_pool = pjsua_pool_create("ring", 1000, 1000);
    if (pjmedia_tonegen_create(g_pool, g_clock_rate, 1, g_clock_rate * 20 / 1000,
                               16, 0, &g_ring_port) == PJ_SUCCESS)
        pjsua_conf_add_port(g_pool, g_ring_port, &g_ring_slot);

    g_started = PJ_TRUE;
    return 0;

fail:
    pjsua_destroy();
    return status;
}

int sp_set_account(const char *server, int port, const char *transport,
                   const char *user, const char *auth_user,
                   const char *password, const char *display_name)
{
    pjsua_acc_config acc;
    char id[512], reg_uri[512], tp_param[32];
    pjsua_transport_id tp;
    pj_status_t status;

    if (!g_started)
        return PJ_EINVALIDOP;
    ensure_thread();
    sp_remove_account();

    if (transport && strcmp(transport, "tcp") == 0) {
        tp = g_tp_tcp;
        snprintf(tp_param, sizeof(tp_param), ";transport=tcp");
    } else if (transport && strcmp(transport, "tls") == 0) {
        tp = g_tp_tls;
        snprintf(tp_param, sizeof(tp_param), ";transport=tls");
    } else {
        tp = g_tp_udp;
        tp_param[0] = '\0';
    }
    if (tp == PJSUA_INVALID_ID)
        return PJ_ENOTSUP;

    snprintf(g_server, sizeof(g_server), "%s", server);
    snprintf(g_transport, sizeof(g_transport), "%s", tp_param[0] ? transport : "udp");
    g_port = port;

    if (display_name && *display_name)
        snprintf(id, sizeof(id), "\"%s\" <sip:%s@%s>", display_name, user, server);
    else
        snprintf(id, sizeof(id), "<sip:%s@%s>", user, server);
    if (port > 0)
        snprintf(reg_uri, sizeof(reg_uri), "sip:%s:%d%s", server, port, tp_param);
    else
        snprintf(reg_uri, sizeof(reg_uri), "sip:%s%s", server, tp_param);

    pjsua_acc_config_default(&acc);
    acc.id = pj_str(id);
    acc.reg_uri = pj_str(reg_uri);
    acc.transport_id = tp;
    acc.cred_count = 1;
    acc.cred_info[0].realm = pj_str("*");
    acc.cred_info[0].scheme = pj_str("digest");
    acc.cred_info[0].username = pj_str((char *)(auth_user && *auth_user ? auth_user : user));
    acc.cred_info[0].data_type = PJSIP_CRED_DATA_PLAIN_PASSWD;
    acc.cred_info[0].data = pj_str((char *)password);
    /* Ask the PBX for voicemail counts (SUBSCRIBE to message-summary). */
    acc.mwi_enabled = PJ_TRUE;
    /* When the PBX can't be reached, keep retrying every 30s or so instead of
     * pjsua's default five minutes, so the phone is back soon after it is. */
    acc.reg_retry_interval = 30;
    acc.reg_first_retry_interval = 5;
    acc.reg_retry_random_interval = 5;

    /* pjsua copies the config, so the stack buffers above are fine. */
    status = pjsua_acc_add(&acc, PJ_TRUE, &g_acc);
    return status;
}

int sp_remove_account(void)
{
    pj_status_t status = PJ_SUCCESS;
    if (!g_started)
        return PJ_EINVALIDOP;
    ensure_thread();
    g_registrar_addr[0] = '\0';
    g_reg_gen++;
    g_reg_attempts = 0;
    if (g_acc != PJSUA_INVALID_ID) {
        status = pjsua_acc_del(g_acc);
        g_acc = PJSUA_INVALID_ID;
    }
    return status;
}

/* Turns "1002" into "sip:1002@server[:port][;transport=x]"; full URIs pass through. */
static void build_uri(const char *dest, char *uri, size_t len)
{
    if (strncmp(dest, "sip:", 4) == 0 || strncmp(dest, "sips:", 5) == 0) {
        snprintf(uri, len, "%s", dest);
    } else {
        char port[16] = "";
        if (g_port > 0)
            snprintf(port, sizeof(port), ":%d", g_port);
        if (strcmp(g_transport, "udp") == 0)
            snprintf(uri, len, "sip:%s@%s%s", dest, g_server, port);
        else
            snprintf(uri, len, "sip:%s@%s%s;transport=%s",
                     dest, g_server, port, g_transport);
    }
}

int sp_make_call(const char *dest)
{
    char uri[512];
    pj_str_t target;
    pjsua_call_id call_id = PJSUA_INVALID_ID;
    pj_status_t status;

    if (!g_started || g_acc == PJSUA_INVALID_ID || !dest || !*dest)
        return -1;
    ensure_thread();

    build_uri(dest, uri, sizeof(uri));
    target = pj_str(uri);
    status = pjsua_call_make_call(g_acc, &target, NULL, NULL, NULL, &call_id);
    if (status != PJ_SUCCESS)
        return -1;
    g_muted[call_id] = PJ_FALSE;
    return call_id;
}

int sp_answer(int call_id)
{
    if (!valid_call(call_id))
        return PJ_EINVAL;
    ensure_thread();
    return pjsua_call_answer(call_id, 200, NULL, NULL);
}

int sp_hangup(int call_id)
{
    if (!valid_call(call_id))
        return PJ_EINVAL;
    ensure_thread();
    return pjsua_call_hangup(call_id, 0, NULL, NULL);
}

void sp_hangup_all(void)
{
    if (!g_started)
        return;
    ensure_thread();
    pjsua_call_hangup_all();
}

int sp_send_dtmf(int call_id, const char *digits)
{
    pjsua_call_send_dtmf_param p;
    if (!valid_call(call_id) || !digits)
        return PJ_EINVAL;
    ensure_thread();
    pjsua_call_send_dtmf_param_default(&p);
    p.method = PJSUA_DTMF_METHOD_RFC2833;
    p.digits = pj_str((char *)digits);
    return pjsua_call_send_dtmf(call_id, &p);
}

int sp_set_mute(int call_id, int mute)
{
    pjsua_conf_port_id slot;
    if (!valid_call(call_id))
        return PJ_EINVAL;
    ensure_thread();
    g_muted[call_id] = mute ? PJ_TRUE : PJ_FALSE;
    slot = pjsua_call_get_conf_port(call_id);
    if (slot == PJSUA_INVALID_ID)
        return 0; /* applied when media comes up */
    if (mute)
        return pjsua_conf_disconnect(0, slot);
    return pjsua_conf_connect(0, slot);
}

int sp_set_hold(int call_id, int hold)
{
    if (!valid_call(call_id))
        return PJ_EINVAL;
    ensure_thread();
    if (hold)
        return pjsua_call_set_hold(call_id, NULL);
    return pjsua_call_reinvite(call_id, PJSUA_CALL_UNHOLD, NULL);
}

int sp_audio_dev_count(void)
{
    if (!g_started)
        return 0;
    ensure_thread();
    /* Refreshing invalidates device ids in use, so only do it when idle. */
    if (pjsua_call_get_count() == 0) {
        pjmedia_aud_dev_refresh();
#if defined(__linux__)
        /* Ids may have moved with a device plugged in or out. */
        if (!g_null_audio && pjmedia_aud_dev_count() > 0 &&
            (g_cap_choice < 0 || g_play_choice < 0))
            apply_audio_devs();
#endif
    }
    return (int)pjmedia_aud_dev_count();
}

int sp_audio_dev_info(int idx, char *name, int name_len, char *driver,
                      int driver_len, int *inputs, int *outputs)
{
    pjmedia_aud_dev_info info;
    pj_status_t status;
    if (!g_started)
        return PJ_EINVALIDOP;
    ensure_thread();
    status = pjmedia_aud_dev_get_info(idx, &info);
    if (status != PJ_SUCCESS)
        return status;
    snprintf(name, name_len, "%s", info.name);
    snprintf(driver, driver_len, "%s", info.driver);
    *inputs = (int)info.input_count;
    *outputs = (int)info.output_count;
    return 0;
}

int sp_set_audio_devs(int capture, int playback)
{
    if (!g_started)
        return PJ_EINVALIDOP;
    ensure_thread();
    g_null_audio = PJ_FALSE;
    g_cap_choice = capture < 0 ? -1 : capture;
    g_play_choice = playback < 0 ? -1 : playback;
    return apply_audio_devs();
}

/* Ringtones built from tone generator patterns: {freq1, freq2, on, off}. */
typedef struct ring_pattern { int count; short t[8][4]; } ring_pattern;
static const ring_pattern RINGTONES[] = {
    /* 0 Chirp: two bright chirps */
    { 2, {{1046, 1318, 350, 150}, {1046, 1318, 350, 2200}} },
    /* 1 Classic: North American bell-style ring */
    { 1, {{440, 480, 2000, 4000}} },
    /* 2 British: double ring */
    { 2, {{400, 450, 400, 200}, {400, 450, 400, 2000}} },
    /* 3 Digital: quick beeps */
    { 4, {{1400, 0, 90, 70}, {1400, 0, 90, 70}, {1400, 0, 90, 70}, {1400, 0, 90, 1500}} },
    /* 4 Chime: rising three notes */
    { 3, {{523, 0, 180, 40}, {659, 0, 180, 40}, {784, 0, 360, 1800}} },
    /* 5 Soft: gentle low pulse */
    { 2, {{392, 523, 500, 300}, {392, 523, 500, 2500}} },
    /* 6 Office: European desk-phone trill */
    { 6, {{880, 1100, 60, 0}, {1100, 880, 60, 0}, {880, 1100, 60, 0},
          {1100, 880, 60, 0}, {880, 1100, 60, 0}, {1100, 880, 60, 2000}} },
};
#define RINGTONE_COUNT ((int)(sizeof(RINGTONES) / sizeof(RINGTONES[0])))

/* One-shot tones (preview, call-waiting beep) leave the tone generator
 * connected to the speaker, which keeps the sound device and microphone open.
 * Unhook it once the tone has finished. */
static void ring_done_cb(void *user_data)
{
    PJ_UNUSED_ARG(user_data);
    if (g_ring_port && !pjmedia_tonegen_is_busy(g_ring_port))
        pjsua_conf_disconnect(g_ring_slot, 0);
}

static void unhook_after(const pjmedia_tone_desc *t, int count)
{
    unsigned ms = 200;
    int i;
    for (i = 0; i < count; i++)
        ms += t[i].on_msec + t[i].off_msec;
    pjsua_schedule_timer2(&ring_done_cb, NULL, ms);
}

int sp_ringtone_count(void)
{
    return RINGTONE_COUNT;
}

int sp_ring(int mode, int tone)
{
    pjmedia_tone_desc t[8];
    int i;
    if (!g_started || g_ring_slot == PJSUA_INVALID_ID)
        return PJ_EINVALIDOP;
    ensure_thread();
    pjmedia_tonegen_stop(g_ring_port);
    pjsua_conf_disconnect(g_ring_slot, 0);
    if (mode == 0)
        return 0;

    pj_bzero(t, sizeof(t));
    if (mode == 1 || mode == 3) {
        const ring_pattern *p;
        if (tone < 0 || tone >= RINGTONE_COUNT)
            tone = 0;
        p = &RINGTONES[tone];
        for (i = 0; i < p->count; i++) {
            t[i].freq1 = p->t[i][0];
            t[i].freq2 = p->t[i][1];
            t[i].on_msec = p->t[i][2];
            t[i].off_msec = p->t[i][3];
        }
        /* mode 3 is a one-shot preview. */
        pjmedia_tonegen_play(g_ring_port, p->count, t,
                             mode == 1 ? PJMEDIA_TONEGEN_LOOP : 0);
        if (mode == 3)
            unhook_after(t, p->count);
    } else {
        t[0].freq1 = 440; t[0].on_msec = 180; t[0].off_msec = 120;
        t[1].freq1 = 440; t[1].on_msec = 180; t[1].off_msec = 100;
        pjmedia_tonegen_play(g_ring_port, 2, t, 0);
        unhook_after(t, 2);
    }
    return pjsua_conf_connect(g_ring_slot, 0);
}

int sp_use_null_audio(void)
{
    if (!g_started)
        return PJ_EINVALIDOP;
    ensure_thread();
    g_null_audio = PJ_TRUE;
    return pjsua_set_null_snd_dev();
}

void sp_set_dnd(int on)
{
    g_dnd = on ? 1 : 0;
}

void sp_set_forward(const char *dest)
{
    if (!dest || !*dest || !g_started) {
        g_forward[0] = '\0';
        return;
    }
    build_uri(dest, g_forward, sizeof(g_forward));
}

int sp_watch(const char *number)
{
    pjsua_buddy_config cfg;
    pjsua_buddy_id id;
    char uri[512];
    pj_status_t status;
    if (!g_started || g_acc == PJSUA_INVALID_ID || !number || !*number)
        return PJ_EINVALIDOP;
    ensure_thread();
    build_uri(number, uri, sizeof(uri));
    pjsua_buddy_config_default(&cfg);
    cfg.uri = pj_str(uri);
    cfg.subscribe = PJ_FALSE;
    cfg.subscribe_dlg_event = PJ_TRUE;
    status = pjsua_buddy_add(&cfg, &id);
    if (status != PJ_SUCCESS)
        return status;
    snprintf(g_watch[id], sizeof(g_watch[id]), "%s", number);
    return 0;
}

void sp_unwatch_all(void)
{
    pjsua_buddy_id ids[PJSUA_MAX_BUDDIES];
    unsigned i, count = PJ_ARRAY_SIZE(ids);
    if (!g_started)
        return;
    ensure_thread();
    if (pjsua_enum_buddies(ids, &count) != PJ_SUCCESS)
        return;
    for (i = 0; i < count; i++) {
        g_watch[ids[i]][0] = '\0';
        pjsua_buddy_del(ids[i]);
    }
}

int sp_transfer(int call_id, const char *dest)
{
    char uri[512];
    pj_str_t target;
    if (!valid_call(call_id) || !dest || !*dest)
        return PJ_EINVAL;
    ensure_thread();
    build_uri(dest, uri, sizeof(uri));
    target = pj_str(uri);
    return pjsua_call_xfer(call_id, &target, NULL);
}

int sp_transfer_attended(int call_id, int dest_call_id)
{
    if (!valid_call(call_id) || !valid_call(dest_call_id))
        return PJ_EINVAL;
    ensure_thread();
    return pjsua_call_xfer_replaces(call_id, dest_call_id,
                                    PJSUA_XFER_NO_REQUIRE_REPLACES, NULL);
}

void sp_shutdown(void)
{
    if (!g_started)
        return;
    ensure_thread();
    g_started = PJ_FALSE;
    g_acc = PJSUA_INVALID_ID;
    if (g_ring_slot != PJSUA_INVALID_ID) {
        pjsua_conf_remove_port(g_ring_slot);
        g_ring_slot = PJSUA_INVALID_ID;
    }
    if (g_ring_port) {
        pjmedia_port_destroy(g_ring_port);
        g_ring_port = NULL;
    }
    if (g_pool) {
        pj_pool_release(g_pool);
        g_pool = NULL;
    }
    pjsua_destroy();
    g_cb = NULL;
}

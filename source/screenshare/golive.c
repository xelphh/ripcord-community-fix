//~ Go Live signaling
// The client that last started a voice connection, set by the DisVoiceLine_StartWorker hook
static DisClient* g_voice_client;
#define GO_LIVE_TIMEOUT_US 25000000
static struct {
    stream_connect_info info;
    char                stream_key[160], endpoint[200];
    u8                  have_create, have_server, connecting;
    i64                 started_us;
} g_golive;
//~ Ripcord internals
static DisVoiceLine* go_live_voice_line(void) {
    return g_voice_client ? g_voice_client->voice_line : NULL;
}
static void* go_live_gateway(void) {
    return g_voice_client ? g_voice_client->session_worker->web_socket : NULL;
}
static u8 go_live_in_voice(void) {
    DisVoiceLine* line = go_live_voice_line();
    return line && line->priv->vlWorker;
}
//~ Gateway
static u8 go_live_send(const char* json) {
    void* gateway = go_live_gateway();
    if (!gateway) {
        return 0;
    }
    QByteArray    json_ba;
    QJsonDocument document;
    QJsonObject   payload;
    QJsonValue    value;
    QByteArray_Constructor(&json_ba, json, (i32) strlen(json));
    QJsonDocument_FromJson(&document, &json_ba, 0);
    QJsonDocument_Object(&document, &payload);
    WebSocketHelpers_SendJsonAsEtf(gateway, QJsonValue_ConstructorQJsonObject(&value, &payload));
    QJsonObject_Destructor(&payload);
    QJsonDocument_Destructor(&document);
    QByteArray_Destructor(&json_ba);
    return 1;
}
static void go_live_copy(char* out, u32 size, ErfStr s) {
    out[0] = 0;
    if (s.length > 0 && (u32) s.length < size) {
        memcpy(out, s.data, (u32) s.length);
        out[s.length] = 0;
    }
}
static DWORD WINAPI go_live_connect(LPVOID param) {
    Unreferenced(param);
    stream_connect_info info = g_golive.info;
    snprintf(info.host, sizeof info.host, "%s", g_golive.endpoint);
    info.port   = 443;
    info.secure = 1;
    char* colon = strrchr(info.host, ':');
    if (colon) {
        info.port = (u16) atoi(colon + 1);
        *colon    = 0;
    }
    stream_connect(&info);
    return 0;
}
static void go_live_maybe_connect(void) {
    if (!g_golive.have_create || !g_golive.have_server || g_golive.connecting) {
        return;
    }
    g_golive.connecting = 1;
    stream_set_status(StreamState_Connecting, L"Connecting...");
    HANDLE thread = CreateThread(NULL, 0, go_live_connect, NULL, 0, NULL);
    if (thread) {
        CloseHandle(thread);
    }
}
static void go_live_on_event(ErfMap* root_map) {
    if (g_stream_state != StreamState_Requesting && g_stream_state != StreamState_Connecting && g_stream_state != StreamState_Live) {
        return;
    }
    ErfMapAny t, d;
    if (!Erf_GetOfType(root_map, S8Lit("t"), ErfTag_Str, &t) || !Erf_GetOfType(root_map, S8Lit("d"), ErfTag_Map, &d)) {
        return;
    }
    String8 event = {
        .cstr = (char*) t.str.data,
        .size = (u64) t.str.length,
    };
    u32 create = S8_Equals(event, S8Lit("STREAM_CREATE"));
    u32 server = S8_Equals(event, S8Lit("STREAM_SERVER_UPDATE"));
    u32 remove = S8_Equals(event, S8Lit("STREAM_DELETE"));
    if (!create && !server && !remove) {
        return;
    }
    char key[160];
    go_live_copy(key, sizeof key, Erf_GetStr(&d.map, S8Lit("stream_key")));
    size_t key_length  = strlen(key);
    size_t user_length = strlen(g_golive.info.user_id);
    if (key_length < user_length || strcmp(key + key_length - user_length, g_golive.info.user_id) != 0) {
        return;
    }
    if (create) {
        strcpy(g_golive.stream_key, key);
        snprintf(g_golive.info.server_id, sizeof g_golive.info.server_id, "%llu", Erf_GetFlake(&d.map, S8Lit("rtc_server_id"), 0));
        g_golive.have_create = 1;
        Log_Debug("Go Live: STREAM_CREATE %s, rtc server %s", g_golive.stream_key, g_golive.info.server_id);
    } else if (server) {
        go_live_copy(g_golive.info.token, sizeof g_golive.info.token, Erf_GetStr(&d.map, S8Lit("token")));
        go_live_copy(g_golive.endpoint, sizeof g_golive.endpoint, Erf_GetStr(&d.map, S8Lit("endpoint")));
        g_golive.have_server = g_golive.info.token[0] && g_golive.endpoint[0];
        Log_Debug("Go Live: STREAM_SERVER_UPDATE endpoint %s", g_golive.endpoint);
    } else {
        stream_fail(L"The stream was ended by Discord.");
        return;
    }
    go_live_maybe_connect();
}
static u8 go_live_begin(i32 width, i32 height, i32 fps, u32 bitrate) {
    DisVoiceLine*     line = go_live_voice_line();
    DisVoiceLinePriv* priv = line ? line->priv : NULL;
    if (!priv || !priv->vlWorker) {
        return ss_fail(L"Join a voice channel first, then start sharing.");
    }
    if (!go_live_gateway()) {
        return ss_fail(L"Couldn't reach Discord's gateway.");
    }
    memset(&g_golive, 0, sizeof g_golive);
    snprintf(g_golive.info.user_id, sizeof g_golive.info.user_id, "%llu", priv->userId);
    QByteArray session;
    QString_ToUtf8(&priv->sessionId, &session);
    snprintf(g_golive.info.session_id, sizeof g_golive.info.session_id, "%.*s", QByteArray_Size(&session), QByteArray_ConstData(&session));
    QByteArray_Destructor(&session);
    g_golive.info.width   = width;
    g_golive.info.height  = height;
    g_golive.info.fps     = fps;
    g_golive.info.bitrate = bitrate;
    g_golive.started_us   = Os_NowMicroseconds();
    char json[320];
    if (priv->guildId == (u64) -1) {
        snprintf(json, sizeof json, "{\"op\":18,\"d\":{\"type\":\"call\",\"guild_id\":null,\"channel_id\":\"%llu\",\"preferred_region\":null}}", priv->channelId);
    } else {
        snprintf(json, sizeof json, "{\"op\":18,\"d\":{\"type\":\"guild\",\"guild_id\":\"%llu\",\"channel_id\":\"%llu\",\"preferred_region\":null}}", priv->guildId, priv->channelId);
    }
    stream_set_status(StreamState_Requesting, L"Asking Discord for a stream...");
    if (!go_live_send(json)) {
        ss_fail(L"Couldn't send the request to Discord.");
        stream_set_status(StreamState_Idle, L"");
        return 0;
    }
    Log_Debug("Go Live: requested a stream for channel %llu", priv->channelId);
    return 1;
}
static void go_live_end(void) {
    if (g_golive.stream_key[0]) {
        char json[260];
        snprintf(json, sizeof json, "{\"op\":19,\"d\":{\"stream_key\":\"%s\"}}", g_golive.stream_key);
        go_live_send(json);
    }
    stream_disconnect();
    memset(&g_golive, 0, sizeof g_golive);
    stream_set_status(StreamState_Idle, L"");
}
static void go_live_tick(void) {
    if ((g_stream_state == StreamState_Requesting || g_stream_state == StreamState_Connecting) && Os_NowMicroseconds() - g_golive.started_us > GO_LIVE_TIMEOUT_US) {
        stream_fail(L"Discord didn't start the stream in time.");
    }
}

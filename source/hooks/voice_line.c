static u8 g_voice_server_update;

static u8 voice_line_has_connect_info(const DisVoiceLinePriv* priv) {
    return priv->sessionId.d->size && priv->token.d->size && priv->endpoint.d->size;
}

// NOTE(Xelph): Called before Ripcord handles the message, because the handler reaches DisVoiceLine_StartWorker from inside
static void voice_line_note_gateway_event(ErfMap* root_map) {
    ErfStr  t     = Erf_GetStr(root_map, S8Lit("t"));
    String8 event = {
        .cstr = (char*) t.data,
        .size = (u64) t.length,
    };
    if (S8_Equals(event, S8Lit("VOICE_SERVER_UPDATE"))) {
        g_voice_server_update = 1;
    }
}

// NOTE(Xelph): Ripcord ignores VOICE_SERVER_UPDATE while it has a voice worker, so a region change never reconnects:
//              its handler stores the new endpoint and token in the voice line and calls this, which returns early when
//              the line isn't idle and a worker exists. If either changed, I retire the old worker and let the original start a new one
static DISVOICELINE_STARTWORKER(DisVoiceLine_StartWorkerHook) {
#if BUILD_SCREENSHARE
    g_voice_client = QObject_Parent(this);
#endif

    DisVoiceLinePriv* priv          = this->priv;
    u8                server_update = g_voice_server_update;
    g_voice_server_update           = 0;

    if (priv && voice_line_has_connect_info(priv)) {
        DisVLWorker* old = priv->vlWorker;

        // NOTE(Xelph): The old connection may already be torn down (disconnected, no worker) before the new server arrived
        if (!old && priv->stateType == DisVoiceLineState_Disconnected && server_update) {
            priv->stateType = DisVoiceLineState_Idle;
        }

        if (old && priv->stateType != DisVoiceLineState_Idle &&
            (!QString_Equals(&priv->endpoint, &old->connEndpoint) || !QString_Equals(&priv->token, &old->connToken))) {
            Log_Debug("Voice server changed, restarting the voice worker");

            // NOTE(Xelph): The old worker's "disconnected" slot posts a completion event to its parent voice line, which deletes
            //              whatever priv->vlWorker is by then, and that would be the new worker. Zeroing the parent pointer
            //              makes the slot do nothing
            old->parentVoiceLine.value = NULL;
            QObject_DeleteLater(old);
            priv->vlWorker  = NULL;
            priv->stateType = DisVoiceLineState_Idle;
        }
    }

    DisVoiceLine_StartWorker(this);
}

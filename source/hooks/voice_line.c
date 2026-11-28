static u8 g_voice_server_update;

static u8 voice_line_string_equal(const QString* a, const QString* b) {
    return a->d->size == b->d->size && memcmp(QTypedArrayData_Data(a->d), QTypedArrayData_Data(b->d), (u64) a->d->size * 2) == 0;
}

static u8 voice_line_has_connect_info(const DisVoiceLinePriv* priv) {
    return priv->sessionId.d->size && priv->token.d->size && priv->endpoint.d->size;
}

// NOTE(Xelph): Called before Ripcord handles the message, because the handler reaches DisVoiceLine_StartWorker from inside
static void voice_line_note_gateway_event(ErfMap* root_map) {
    ErfStr t = Erf_GetStr(root_map, S8Lit("t"));
    if (t.length == sizeof "VOICE_SERVER_UPDATE" - 1 && memcmp(t.data, "VOICE_SERVER_UPDATE", t.length) == 0) {
        g_voice_server_update = 1;
    }
}

// NOTE(Xelph): Ripcord ignores VOICE_SERVER_UPDATE while it has a voice worker, so a region change never reconnects:
//              its handler stores the new endpoint and token in the voice line and calls this, which returns early when
//              stateType != 0 and a worker exists. If either changed, I retire the old worker and let the original start a new one
static DISVOICELINE_STARTWORKER(DisVoiceLine_StartWorkerHook) {
    DisVoiceLinePriv* priv          = this->priv;
    u8                server_update = g_voice_server_update;
    g_voice_server_update           = 0;

    if (priv && voice_line_has_connect_info(priv)) {
        DisVLWorker* old = priv->vlWorker;

        // NOTE(Xelph): The old connection may already be torn down (state 4, no worker) before the new server arrived
        if (!old && priv->stateType == 4 && server_update) {
            priv->stateType = 0;
        }

        if (old && priv->stateType != 0 &&
            (!voice_line_string_equal(&priv->endpoint, &old->connEndpoint) || !voice_line_string_equal(&priv->token, &old->connToken))) {
            Log_Debug("Voice server changed, restarting the voice worker");

            // NOTE(Xelph): The old worker's "disconnected" slot posts a completion event to its parent voice line, which deletes
            //              whatever priv->vlWorker is by then, and that would be the new worker. Zeroing the parent pointer
            //              makes the slot do nothing
            *(u64*) (old->parentVoiceLine + 8) = 0;
            QObject_DeleteLater(old);
            priv->vlWorker  = NULL;
            priv->stateType = 0;
        }
    }

    DisVoiceLine_StartWorker(this);
}

//~ Stream RTP, encryption and pacing
static void stream_set_status(stream_state state, const wchar_t* text) {
    g_stream_state = state;
    wcsncpy(g_stream_text, text, ArrayCount(g_stream_text) - 1);
    g_stream_text[ArrayCount(g_stream_text) - 1] = 0;
}
static void stream_fail(const wchar_t* text) {
    stream_set_status(StreamState_Failed, text);
    Log_Debug("Go Live failed: %ls", text);
}
//~ Encryption
static u8 stream_crypto_init(void) {
    stream_conn* c = &g_stream;
    if (BCryptOpenAlgorithmProvider(&c->alg, BCRYPT_AES_ALGORITHM, NULL, 0) != 0) {
        return 0;
    }
    if (BCryptSetProperty(c->alg, BCRYPT_CHAINING_MODE, (PUCHAR) BCRYPT_CHAIN_MODE_GCM, sizeof BCRYPT_CHAIN_MODE_GCM, 0) != 0) {
        return 0;
    }
    return BCryptGenerateSymmetricKey(c->alg, &c->bkey, NULL, 0, c->key, sizeof c->key, 0) == 0;
}
static BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO stream_gcm(u8* nonce, const u8* aad, u32 aad_len, const u8* tag) {
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce, info.cbNonce = 12;
    info.pbAuthData = (PUCHAR) aad, info.cbAuthData = aad_len;
    info.pbTag = (PUCHAR) tag, info.cbTag = STREAM_TAG_SIZE;
    return info;
}
static u32 stream_seal(u8* packet, u32 header_len, const u8* payload, u32 payload_size) {
    stream_conn* c = &g_stream;
    if (payload_size == 0 || !c->bkey || header_len + payload_size + STREAM_TAG_SIZE + STREAM_COUNTER_SIZE > STREAM_PACKET_MAX) {
        return 0;
    }
    u32 counter   = (u32) InterlockedIncrement(&c->nonce) - 1;
    u8  nonce[12] = { 0 };
    memcpy(nonce, &counter, STREAM_COUNTER_SIZE);
    u8                                    tag[STREAM_TAG_SIZE];
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info    = stream_gcm(nonce, packet, header_len, tag);
    ULONG                                 written = 0;
    if (BCryptEncrypt(c->bkey, (PUCHAR) payload, payload_size, &info, NULL, 0, packet + header_len, payload_size, &written, 0) != 0) {
        return 0;
    }
    memcpy(packet + header_len + written, tag, sizeof tag);
    memcpy(packet + header_len + written + sizeof tag, &counter, STREAM_COUNTER_SIZE);
    return header_len + written + (u32) sizeof tag + STREAM_COUNTER_SIZE;
}
static u32 stream_open(const u8* data, u32 aad_len, u32 size, u8* out) {
    stream_conn* c = &g_stream;
    if (!c->bkey || size < aad_len + STREAM_TAG_SIZE + STREAM_COUNTER_SIZE) {
        return 0;
    }
    u32 cipher_len = size - aad_len - STREAM_TAG_SIZE - STREAM_COUNTER_SIZE;
    u8  nonce[12]  = { 0 };
    memcpy(nonce, data + size - STREAM_COUNTER_SIZE, STREAM_COUNTER_SIZE);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info    = stream_gcm(nonce, data, aad_len, data + aad_len + cipher_len);
    ULONG                                 written = 0;
    if (BCryptDecrypt(c->bkey, (PUCHAR) (data + aad_len), cipher_len, &info, NULL, 0, out, cipher_len, &written, 0) != 0) {
        return 0;
    }
    return written;
}
static u32 stream_rtp_header(u8* buffer, u8 marker, u8 payload_type, u16 sequence, u32 timestamp, u32 ssrc) {
    buffer[0] = 0x80;
    buffer[1] = (u8) ((marker ? 0x80 : 0) | (payload_type & 0x7F));
    WriteU16BE(buffer + 2, sequence);
    WriteU32BE(buffer + 4, timestamp);
    WriteU32BE(buffer + 8, ssrc);
    return 12;
}
//~ Pacing
static void stream_refill_tokens(void) {
    stream_conn* c   = &g_stream;
    stream_tx*   tx  = &c->tx;
    i64          now = Os_NowMicroseconds();
    if (tx->pacing_last_us == 0) {
        tx->tokens         = STREAM_BUCKET_BYTES;
        tx->pacing_last_us = now;
        return;
    }
    double rate = (double) c->info.bitrate * STREAM_PACE_FACTOR / 8.0;
    tx->tokens += (double) (now - tx->pacing_last_us) * rate / 1000000.0;
    if (tx->tokens > STREAM_BUCKET_BYTES) {
        tx->tokens = STREAM_BUCKET_BYTES;
    }
    tx->pacing_last_us = now;
}
static void stream_queue_flush(void) {
    stream_tx* tx   = &g_stream.tx;
    tx->queue_head  = 0;
    tx->queue_count = 0;
    tx->queue_bytes = 0;
}
static void stream_pump(void) {
    stream_conn* c  = &g_stream;
    stream_tx*   tx = &c->tx;
    if (c->sock == INVALID_SOCKET || tx->queue_count == 0) {
        return;
    }
    stream_refill_tokens();
    while (tx->queue_count > 0) {
        stream_datagram* front = &tx->queue[tx->queue_head];
        if (tx->tokens < (double) front->size) {
            break;
        }
        tx->tokens -= (double) front->size;
        send(c->sock, (const char*) front->data, (int) front->size, 0);
        tx->queue_bytes -= front->size;
        tx->queue_head = (tx->queue_head + 1) % STREAM_QUEUE_MAX;
        --tx->queue_count;
    }
}
static void stream_queue_datagram(const u8* data, u32 size) {
    stream_conn* c  = &g_stream;
    stream_tx*   tx = &c->tx;
    stream_refill_tokens();
    if (tx->queue_count == 0 && tx->tokens >= (double) size) {
        tx->tokens -= (double) size;
        send(c->sock, (const char*) data, (int) size, 0);
        return;
    }
    if (tx->queue_count == STREAM_QUEUE_MAX) {
        stream_queue_flush();
    }
    stream_datagram* slot = &tx->queue[(tx->queue_head + tx->queue_count) % STREAM_QUEUE_MAX];
    memcpy(slot->data, data, size);
    slot->size = size;
    ++tx->queue_count;
    tx->queue_bytes += size;
    SetEvent(c->wake_event);
    u64 max_backlog = c->info.bitrate / 8 / STREAM_MAX_BACKLOG_S;
    if (tx->queue_bytes > max_backlog) {
        stream_queue_flush();
        ss_request_key();
    }
}
//~ Packetizing
static void stream_send_rtp(const u8* payload, u32 payload_size, u32 timestamp, u8 marker) {
    stream_conn* c  = &g_stream;
    stream_tx*   tx = &c->tx;
    if (payload_size == 0 || payload_size > STREAM_MAX_PAYLOAD + STREAM_TAG_SIZE) {
        return;
    }
    u8  packet[STREAM_PACKET_MAX];
    u16 sequence   = tx->video_sequence++;
    u32 header_len = stream_rtp_header(packet, marker, STREAM_PT_VIDEO, sequence, timestamp, c->video_ssrc);
    u32 size       = stream_seal(packet, header_len, payload, payload_size);
    if (size == 0) {
        return;
    }
    stream_history_entry* entry = &tx->history[sequence % STREAM_HISTORY];
    entry->sequence             = sequence;
    entry->size                 = (u16) payload_size;
    entry->timestamp            = timestamp;
    entry->marker               = marker;
    memcpy(entry->payload, payload, payload_size);
    stream_queue_datagram(packet, size);
}
static void stream_send_nal(const u8* nal, u32 length, u32 timestamp, u8 last_nal) {
    if (length == 0) {
        return;
    }
    if (length <= STREAM_MAX_PAYLOAD) {
        stream_send_rtp(nal, length, timestamp, last_nal);
        return;
    }
    u8  indicator = (u8) ((nal[0] & 0xE0) | 28);
    u8  type      = nal[0] & 0x1F;
    u32 offset    = 1;
    u8  first     = 1;
    u8  fragment[STREAM_MAX_PAYLOAD];
    while (offset < length) {
        u32 chunk = length - offset;
        if (chunk > STREAM_MAX_PAYLOAD - 2) {
            chunk = STREAM_MAX_PAYLOAD - 2;
        }
        u8 last_fragment = offset + chunk >= length;
        fragment[0]      = indicator;
        fragment[1]      = (u8) ((first ? 0x80 : 0) | (last_fragment ? 0x40 : 0) | type);
        memcpy(fragment + 2, nal + offset, chunk);
        stream_send_rtp(fragment, chunk + 2, timestamp, last_nal && last_fragment);
        offset += chunk;
        first = 0;
    }
}
static void stream_send_annex_b(const u8* data, u32 length, u32 timestamp) {
    u32 starts[64];
    u32 start_lengths[64];
    u32 count = 0;
    for (u32 i = 0; i + 3 <= length && count < ArrayCount(starts); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            starts[count]        = i + 3;
            start_lengths[count] = i > 0 && data[i - 1] == 0 ? 4 : 3;
            ++count;
            i += 2;
        }
    }
    if (count == 0) {
        stream_send_nal(data, length, timestamp, 1);
        return;
    }
    for (u32 n = 0; n < count; ++n) {
        u32 end = n + 1 < count ? starts[n + 1] - start_lengths[n + 1] : length;
        while (end > starts[n] && data[end - 1] == 0) {
            --end;
        }
        stream_send_nal(data + starts[n], end - starts[n], timestamp, n + 1 == count);
    }
}
static void stream_send_frame(const u8* data, u32 size, u32 rtp_timestamp) {
    stream_conn* c = &g_stream;
    if (!InterlockedCompareExchange(&c->ready, 0, 0) || c->sock == INVALID_SOCKET || !data || size == 0) {
        return;
    }
    EnterCriticalSection(&g_stream_send_lock);
    const u8* frame        = data;
    u32       frame_length = size;
    if (c->dave.use_dave) {
        EnterCriticalSection(&g_stream_dave_lock);
        size_t capacity = c->dave.encryptor ? daveEncryptorGetMaxCiphertextByteSize(c->dave.encryptor, DAVE_MEDIA_TYPE_VIDEO, size) : 0;
        u8*    cipher   = capacity && daveEncryptorHasKeyRatchet(c->dave.encryptor) ? (u8*) Arena_Push(&t_scratch, capacity) : NULL;
        size_t written  = 0;
        if (cipher &&
            daveEncryptorEncrypt(c->dave.encryptor, DAVE_MEDIA_TYPE_VIDEO, c->video_ssrc, data, size, cipher, capacity, &written) ==
                DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) {
            frame        = cipher;
            frame_length = (u32) written;
        } else {
            frame_length = 0;
        }
        LeaveCriticalSection(&g_stream_dave_lock);
    }
    if (frame_length) {
        stream_send_annex_b(frame, frame_length, rtp_timestamp);
        stream_pump();
    }
    LeaveCriticalSection(&g_stream_send_lock);
}
//~ Retransmission
static void stream_resend_packet(u16 sequence) {
    stream_conn*          c     = &g_stream;
    stream_tx*            tx    = &c->tx;
    stream_history_entry* entry = &tx->history[sequence % STREAM_HISTORY];
    if (entry->sequence != sequence || entry->size == 0) {
        return;
    }
    i64 now = Os_NowMicroseconds();
    if (now - tx->rtx_window_start_us >= 1000000) {
        tx->rtx_window_start_us = now;
        tx->rtx_window_bytes    = 0;
    }
    u32 rtx_budget = c->info.bitrate / 8 / STREAM_RTX_SHARE;
    if (tx->rtx_window_bytes + entry->size > rtx_budget) {
        return;
    }
    tx->rtx_window_bytes += entry->size;
    u8 rtx[STREAM_MAX_PAYLOAD + STREAM_TAG_SIZE + 2];
    WriteU16BE(rtx, sequence);
    memcpy(rtx + 2, entry->payload, entry->size);
    u8  packet[STREAM_PACKET_MAX];
    u32 header_len = stream_rtp_header(packet, entry->marker, STREAM_PT_RTX, tx->rtx_sequence, entry->timestamp, c->rtx_ssrc);
    u32 size       = stream_seal(packet, header_len, rtx, entry->size + 2u);
    if (size) {
        ++tx->rtx_sequence;
        stream_queue_datagram(packet, size);
    }
}
static void stream_on_nack(const u8* data, u32 size) {
    u8  plain[STREAM_PACKET_MAX];
    u32 plain_length = stream_open(data, RTCP_MIN_SIZE, size, plain);
    if (plain_length < RTCP_MIN_SIZE) {
        return;
    }
    EnterCriticalSection(&g_stream_send_lock);
    const u8* entries = plain + 4;
    for (u32 i = 0; i < (plain_length - 4) / 4; ++i) {
        u16 first   = ReadU16BE(entries + i * 4);
        u16 bitmask = ReadU16BE(entries + i * 4 + 2);
        stream_resend_packet(first);
        for (u32 bit = 0; bit < 16; ++bit) {
            if (bitmask & (1u << bit)) {
                stream_resend_packet((u16) (first + bit + 1));
            }
        }
    }
    stream_pump();
    LeaveCriticalSection(&g_stream_send_lock);
}

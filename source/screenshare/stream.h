#define STREAM_PT_VIDEO      101
#define STREAM_PT_RTX        102
#define STREAM_MAX_PAYLOAD   1100
#define STREAM_HISTORY       1024
#define STREAM_QUEUE_MAX     512
#define STREAM_MAX_USERS     64
#define STREAM_PACKET_MAX    2048
#define STREAM_MESSAGE_MAX   (1u << 20)
#define STREAM_TAG_SIZE      16
#define STREAM_COUNTER_SIZE  4
#define STREAM_BUCKET_BYTES  (48.0 * 1024.0)
#define STREAM_PACE_FACTOR   2.0
#define STREAM_RTX_SHARE     5
#define STREAM_MAX_BACKLOG_S 2
#define RTCP_TYPE_FIRST      200
#define RTCP_TYPE_LAST       207
#define RTCP_TYPE_NACK       205
#define RTCP_TYPE_PSFB       206
#define RTCP_FORMAT_NACK     1
#define RTCP_FORMAT_PLI      1
#define RTCP_FORMAT_FIR      4
#define RTCP_MIN_SIZE        8
#define STREAM_FREE(p, fn) \
    do {                   \
        if (p) {           \
            fn(p);         \
            (p) = NULL;    \
        }                  \
    } while (0)
typedef enum {
    StreamState_Idle,
    StreamState_Requesting,
    StreamState_Connecting,
    StreamState_Live,
    StreamState_Failed,
} stream_state;
typedef struct {
    u16 sequence, size;
    u32 timestamp;
    u8  marker, payload[STREAM_MAX_PAYLOAD + STREAM_TAG_SIZE];
} stream_history_entry;
typedef struct {
    u32 size;
    u8  data[STREAM_PACKET_MAX];
} stream_datagram;
typedef struct {
    char host[160], server_id[40], user_id[40], session_id[96], token[320];
    u16  port;
    u8   secure;
    i32  width, height, fps;
    u32  bitrate;
} stream_connect_info;
typedef struct {
    u8                   use_dave;
    u16                  dave_version;
    u32                  user_count;
    i64                  pending_downgrade_tid;
    char                 users[STREAM_MAX_USERS][24];
    DAVESessionHandle    session;
    DAVEEncryptorHandle  encryptor;
    DAVEKeyRatchetHandle ratchet;
} stream_dave;
typedef struct {
    u16                  video_sequence, rtx_sequence;
    u32                  queue_head, queue_count, rtx_window_bytes;
    u64                  queue_bytes;
    i64                  pacing_last_us, rtx_window_start_us;
    double               tokens;
    stream_history_entry history[STREAM_HISTORY];
    stream_datagram      queue[STREAM_QUEUE_MAX];
} stream_tx;
typedef struct {
    stream_connect_info info;
    stream_dave         dave;
    stream_tx           tx;
    HINTERNET           h_session, h_connect, h_ws;
    SOCKET              sock;
    HANDLE              connect_thread, udp_thread, heartbeat_thread, sender_thread, stop_event, wake_event;
    volatile LONG       stop, ready, nonce, last_seq;
    u64                 server_id_num;
    i32                 heartbeat_ms, video_quality;
    u32                 ssrc, video_ssrc, rtx_ssrc;
    u8                  key[32];
    char                video_rid[16];
    BCRYPT_ALG_HANDLE   alg;
    BCRYPT_KEY_HANDLE   bkey;
} stream_conn;
static stream_conn      g_stream;
static CRITICAL_SECTION g_stream_ws_lock;
static CRITICAL_SECTION g_stream_send_lock;
static CRITICAL_SECTION g_stream_dave_lock;
static u8               g_stream_locks_ready;
static u8               g_stream_used;
static stream_state     g_stream_state;
static wchar_t          g_stream_text[120];

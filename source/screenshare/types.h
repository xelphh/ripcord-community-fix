//~ Screenshare types
enum {
    SsKind_None,
    SsKind_Application,
    SsKind_Screen,
};
typedef struct {
    u32     kind, height, fps, quality;
    HWND    window;
    RECT    screen;
    wchar_t name[160];
    u8      software;
} ss_config;
typedef struct {
    double fps, kbps;
} ss_stats;
void                            ss_ui_init(void);
static u8                       go_live_begin(i32 width, i32 height, i32 fps, u32 bitrate);
static void                     go_live_end(void);
static void                     stream_send_frame(const u8* data, u32 size, u32 rtp_timestamp);
static void                     audio_start(void);
static void                     audio_stop(void);
static __declspec(thread) Arena t_scratch;

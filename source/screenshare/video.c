//~ Screenshare capture, conversion and encoding
#define SS_MAX_WIDTH      2560
#define SS_MIN_SIZE       16
#define SS_GOP_SECONDS    2
#define SS_CLOCK_HZ       90000
#define SS_MIN_FPS        5
#define SS_START_WAIT     10000
#define SS_STOP_WAIT      5000
#define SS_DXGI_WAIT      100
#define SS_DRAIN_ATTEMPTS 4
#define SS_ASYNC_WAIT_MS  4
#define SS_STALL_SECONDS  2
#define SS_BFRAMES        0
#define SS_IDLE_FPS       5
static const GUID SS_CLSID_VIDEO_PROCESSOR = {
    0x88753B26,
    0x5B24,
    0x49BD,
    { 0xB2, 0xE7, 0x0C, 0x44, 0x5C, 0x78, 0xC9, 0x82 }
};
typedef struct {
    ss_config               config;
    RECT                    rect;
    HMONITOR                monitor;
    HCURSOR                 cursor;
    POINT                   cursor_hot;
    HANDLE                  thread, ready;
    volatile LONG           stop, need_key;
    i32                     src_w, src_h, enc_w, enc_h, fps, need_input, empty_ticks;
    u32                     bitrate, sps_pps_size, last_timestamp, tick, frames, converted;
    u64                     bytes;
    i64                     start_us, stats_us;
    u8                      started, gpu, hardware, async, sps_pps[256];
    u8                      changed, convert_provides, encoder_provides;
    POINT                   cursor_at;
    u8 *                    clean_bits, *shown_bits;
    HDC                     clean_dc, shown_dc;
    HBITMAP                 clean_bmp, shown_bmp;
    ID3D11Device*           device;
    ID3D11DeviceContext*    context;
    IDXGIOutputDuplication* duplication;
    ID3D11Texture2D *       staging, *clean_texture, *shown_texture;
    IMFDXGIDeviceManager*   manager;
    IMFTransform *          convert, *encoder;
    IMFActivate*            activate;
    IMFMediaEventGenerator* events;
    IMFSample *             convert_in, *convert_out, *coded;
} ss_engine;
static ss_engine g_engine;
static ss_stats  g_ss_stats;
static wchar_t   g_ss_error[160];
static u8        g_ss_active;
#define SS_RELEASE(p)                                            \
    do {                                                         \
        if (p) {                                                 \
            ((IUnknown*) (p))->lpVtbl->Release((IUnknown*) (p)); \
            (p) = NULL;                                          \
        }                                                        \
    } while (0)
static u8 ss_fail(const wchar_t* message) {
    wcsncpy(g_ss_error, message, ArrayCount(g_ss_error) - 1);
    g_ss_error[ArrayCount(g_ss_error) - 1] = 0;
    return 0;
}
static u64 ss_pack(u32 high, u32 low) {
    return ((u64) high << 32) | low;
}
static void ss_request_key(void) {
    InterlockedExchange(&g_engine.need_key, 1);
}
static void ss_output_size(const ss_config* config, i32 src_w, i32 src_h) {
    ss_engine* e      = &g_engine;
    i32        height = (i32) config->height;
    if (config->kind == SsKind_Screen && height > src_h) {
        height = src_h;
    }
    i32 width = (i32) ((i64) src_w * height / src_h);
    if (width > SS_MAX_WIDTH) {
        height = (i32) ((i64) height * SS_MAX_WIDTH / width);
        width  = SS_MAX_WIDTH;
    }
    e->enc_w = (width & ~1) < SS_MIN_SIZE ? SS_MIN_SIZE : width & ~1;
    e->enc_h = (height & ~1) < SS_MIN_SIZE ? SS_MIN_SIZE : height & ~1;
}
static u32 ss_bitrate(void) {
    static const double bits_per_pixel[] = { 0.04, 0.07, 0.10 };
    static const double minimum[]        = { 1500000.0, 2000000.0, 3000000.0 };
    static const double maximum[]        = { 4000000.0, 8000000.0, 10000000.0 };
    ss_engine*          e                = &g_engine;
    u32                 level            = e->config.quality > 2 ? 2 : e->config.quality;
    double              bitrate          = (double) e->enc_w * e->enc_h * e->fps * bits_per_pixel[level];
    return (u32) (bitrate < minimum[level] ? minimum[level] : bitrate > maximum[level] ? maximum[level]
                                                                                       : bitrate);
}
//~ Capture
static HBITMAP ss_create_dib(HDC* dc, i32 width, i32 height, u8** bits) {
    BITMAPINFO info = {
        .bmiHeader = {
                      sizeof info.bmiHeader,
                      width,
                      -height,
                      1,
                      32,
                      BI_RGB,
                      },
    };
    HBITMAP bitmap = CreateDIBSection(NULL, &info, DIB_RGB_COLORS, (void**) bits, NULL, 0);
    if (bitmap) {
        if (!*dc) {
            *dc = CreateCompatibleDC(NULL);
        }
        DeleteObject(SelectObject(*dc, bitmap));
    }
    return bitmap;
}
static HRESULT ss_make_device(IDXGIAdapter* adapter) {
    ss_engine*        e = &g_engine;
    D3D_FEATURE_LEVEL level;
    D3D_DRIVER_TYPE   type  = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    UINT              flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT           hr    = D3D11CreateDevice(adapter, type, NULL, flags, NULL, 0, D3D11_SDK_VERSION, &e->device, &level, &e->context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(adapter, type, NULL, flags & ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &e->device, &level,
                               &e->context);
    }
    return hr;
}
static u8 ss_init_duplication(void) {
    ss_engine* e = &g_engine;
    SS_RELEASE(e->duplication);
    SS_RELEASE(e->context);
    SS_RELEASE(e->device);
    IDXGIFactory1* factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void**) &factory))) {
        return 0;
    }
    IDXGIAdapter1* adapter = NULL;
    IDXGIOutput*   output  = NULL;
    for (UINT a = 0; !output && IDXGIFactory1_EnumAdapters1(factory, a, &adapter) == S_OK; ++a) {
        for (UINT o = 0; !output && IDXGIAdapter1_EnumOutputs(adapter, o, &output) == S_OK; ++o) {
            DXGI_OUTPUT_DESC desc;
            IDXGIOutput_GetDesc(output, &desc);
            if (desc.Monitor != e->monitor) {
                SS_RELEASE(output);
            }
        }
        if (!output) {
            SS_RELEASE(adapter);
        }
    }
    SS_RELEASE(factory);
    if (!output) {
        return 0;
    }
    HRESULT hr = ss_make_device((IDXGIAdapter*) adapter);
    SS_RELEASE(adapter);
    IDXGIOutput1* output1 = NULL;
    if (SUCCEEDED(hr) && SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void**) &output1))) {
        hr = IDXGIOutput1_DuplicateOutput(output1, (IUnknown*) e->device, &e->duplication);
    }
    SS_RELEASE(output1);
    SS_RELEASE(output);
    return e->duplication != NULL;
}
static u8 ss_grab_screen(UINT wait_ms) {
    ss_engine*              e        = &g_engine;
    DXGI_OUTDUPL_FRAME_INFO info     = { 0 };
    IDXGIResource*          resource = NULL;
    HRESULT                 hr       = IDXGIOutputDuplication_AcquireNextFrame(e->duplication, wait_ms, &info, &resource);
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        ss_init_duplication();
        return 0;
    }
    if (FAILED(hr)) {
        return 0;
    }
    ID3D11Texture2D* texture = NULL;
    IDXGIResource_QueryInterface(resource, &IID_ID3D11Texture2D, (void**) &texture);
    SS_RELEASE(resource);
    e->changed |= info.LastPresentTime.QuadPart != 0;
    u8 copied = 0;
    if (texture && e->gpu) {
        ID3D11DeviceContext_CopyResource(e->context, (ID3D11Resource*) e->clean_texture, (ID3D11Resource*) texture);
        copied = 1;
    } else if (texture) {
        D3D11_TEXTURE2D_DESC desc;
        ID3D11Texture2D_GetDesc(texture, &desc);
        if (!e->staging) {
            desc.Usage          = D3D11_USAGE_STAGING;
            desc.BindFlags      = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.MiscFlags      = 0;
            ID3D11Device_CreateTexture2D(e->device, &desc, NULL, &e->staging);
        }
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (e->staging) {
            ID3D11DeviceContext_CopyResource(e->context, (ID3D11Resource*) e->staging, (ID3D11Resource*) texture);
            if (SUCCEEDED(ID3D11DeviceContext_Map(e->context, (ID3D11Resource*) e->staging, 0, D3D11_MAP_READ, 0, &mapped))) {
                for (i32 y = 0; y < e->src_h; ++y) {
                    memcpy(e->clean_bits + (u64) y * e->src_w * 4, (const u8*) mapped.pData + (u64) y * mapped.RowPitch, (u64) e->src_w * 4);
                }
                ID3D11DeviceContext_Unmap(e->context, (ID3D11Resource*) e->staging, 0);
                copied = 1;
            }
        }
        SS_RELEASE(texture);
    }
    IDXGIOutputDuplication_ReleaseFrame(e->duplication);
    return copied;
}
static u8 ss_grab_window(void) {
    ss_engine* e = &g_engine;
    RECT       rect;
    if (!GetWindowRect(e->config.window, &rect) || IsIconic(e->config.window)) {
        return 0;
    }
    e->rect = rect;
    if (!PrintWindow(e->config.window, e->clean_dc, 2)) {
        return 0;
    }
    if (e->gpu) {
        ID3D11DeviceContext_UpdateSubresource(e->context, (ID3D11Resource*) e->clean_texture, 0, NULL, e->clean_bits, (UINT) e->src_w * 4, 0);
    }
    return 1;
}
static void ss_draw_cursor(void) {
    ss_engine*     e       = &g_engine;
    IDXGISurface1* surface = NULL;
    HDC            dc      = e->shown_dc;
    if (e->gpu) {
        ID3D11DeviceContext_CopyResource(e->context, (ID3D11Resource*) e->shown_texture, (ID3D11Resource*) e->clean_texture);
        ID3D11Texture2D_QueryInterface(e->shown_texture, &IID_IDXGISurface1, (void**) &surface);
        if (!surface || FAILED(IDXGISurface1_GetDC(surface, FALSE, &dc))) {
            SS_RELEASE(surface);
            return;
        }
    } else {
        memcpy(e->shown_bits, e->clean_bits, (u64) e->src_w * e->src_h * 4);
    }
    CURSORINFO cursor = {
        sizeof cursor,
    };
    if (GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING)) {
        if (cursor.hCursor != e->cursor) {
            ICONINFO info;
            if (GetIconInfo(cursor.hCursor, &info)) {
                e->cursor     = cursor.hCursor;
                e->cursor_hot = (POINT){
                    (LONG) info.xHotspot,
                    (LONG) info.yHotspot,
                };
                DeleteObject(info.hbmColor);
                DeleteObject(info.hbmMask);
            }
        }
        DrawIconEx(dc, cursor.ptScreenPos.x - e->rect.left - e->cursor_hot.x, cursor.ptScreenPos.y - e->rect.top - e->cursor_hot.y, cursor.hCursor, 0,
                   0, 0, NULL, DI_NORMAL);
    }
    if (surface) {
        IDXGISurface1_ReleaseDC(surface, NULL);
        SS_RELEASE(surface);
    }
}
static u8 ss_provides_samples(IMFTransform* transform) {
    MFT_OUTPUT_STREAM_INFO info = { 0 };
    IMFTransform_GetOutputStreamInfo(transform, 0, &info);
    return (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
}
static IMFMediaType* ss_video_type(const GUID* subtype, i32 width, i32 height) {
    ss_engine*    e    = &g_engine;
    IMFMediaType* type = NULL;
    MFCreateMediaType(&type);
    IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, subtype);
    IMFMediaType_SetUINT64(type, &MF_MT_FRAME_SIZE, ss_pack((u32) width, (u32) height));
    IMFMediaType_SetUINT64(type, &MF_MT_FRAME_RATE, ss_pack((u32) e->fps, 1));
    IMFMediaType_SetUINT64(type, &MF_MT_PIXEL_ASPECT_RATIO, ss_pack(1, 1));
    IMFMediaType_SetUINT32(type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    return type;
}
static IMFSample* ss_make_sample(u32 size) {
    IMFSample*      sample = NULL;
    IMFMediaBuffer* buffer = NULL;
    MFCreateSample(&sample);
    MFCreateMemoryBuffer(size, &buffer);
    IMFSample_AddBuffer(sample, buffer);
    IMFMediaBuffer_Release(buffer);
    return sample;
}
//~ GPU path
static u8 ss_init_gpu(void) {
    ss_engine* e = &g_engine;
    if (!e->device || !e->context) {
        return 0;
    }
    ID3D11Multithread* multithread = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(e->device, &IID_ID3D11Multithread, (void**) &multithread))) {
        ID3D11Multithread_SetMultithreadProtected(multithread, TRUE);
        ID3D11Multithread_Release(multithread);
    }
    UINT token = 0;
    if (FAILED(MFCreateDXGIDeviceManager(&token, &e->manager)) || FAILED(IMFDXGIDeviceManager_ResetDevice(e->manager, (IUnknown*) e->device, token))) {
        return 0;
    }
    D3D11_TEXTURE2D_DESC desc = {
        (UINT) e->src_w,
        (UINT) e->src_h,
        1,
        1,
        DXGI_FORMAT_B8G8R8A8_UNORM,
        {
          1,
          0,
          },
        D3D11_USAGE_DEFAULT,
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
        0,
        0,
    };
    if (FAILED(ID3D11Device_CreateTexture2D(e->device, &desc, NULL, &e->clean_texture))) {
        return 0;
    }
    desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    if (FAILED(ID3D11Device_CreateTexture2D(e->device, &desc, NULL, &e->shown_texture))) {
        return 0;
    }
    e->gpu = 1;
    return 1;
}
static u8 ss_init_convert(void) {
    ss_engine* e = &g_engine;
    if (FAILED(CoCreateInstance(&SS_CLSID_VIDEO_PROCESSOR, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void**) &e->convert))) {
        return 0;
    }
    if (e->gpu) {
        IMFTransform_ProcessMessage(e->convert, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR) e->manager);
    }
    IMFMediaType* in = ss_video_type(&MFVideoFormat_RGB32, e->src_w, e->src_h);
    IMFMediaType_SetUINT32(in, &MF_MT_DEFAULT_STRIDE, (UINT32) (e->src_w * 4));
    IMFMediaType* out = ss_video_type(&MFVideoFormat_NV12, e->enc_w, e->enc_h);
    u8            ok  = SUCCEEDED(IMFTransform_SetInputType(e->convert, 0, in, 0)) && SUCCEEDED(IMFTransform_SetOutputType(e->convert, 0, out, 0));
    IMFMediaType_Release(in);
    IMFMediaType_Release(out);
    if (!ok) {
        return 0;
    }
    e->convert_provides = ss_provides_samples(e->convert);
    i32 fit_w = e->enc_w, fit_h = (i32) ((i64) e->src_h * e->enc_w / e->src_w);
    if (fit_h > e->enc_h) {
        fit_h = e->enc_h;
        fit_w = (i32) ((i64) e->src_w * e->enc_h / e->src_h);
    }
    IMFVideoProcessorControl* control = NULL;
    if (SUCCEEDED(IMFTransform_QueryInterface(e->convert, &IID_IMFVideoProcessorControl, (void**) &control))) {
        RECT fit = {
            (e->enc_w - fit_w) / 2,
            (e->enc_h - fit_h) / 2,
            (e->enc_w + fit_w) / 2,
            (e->enc_h + fit_h) / 2,
        };
        IMFVideoProcessorControl_SetDestinationRectangle(control, &fit);
        IMFVideoProcessorControl_Release(control);
    }
    if (e->gpu) {
        IMFMediaBuffer* buffer = NULL;
        if (FAILED(MFCreateDXGISurfaceBuffer(&IID_ID3D11Texture2D, (IUnknown*) e->shown_texture, 0, FALSE, &buffer))) {
            return 0;
        }
        MFCreateSample(&e->convert_in);
        IMFSample_AddBuffer(e->convert_in, buffer);
        IMFMediaBuffer_Release(buffer);
        return e->convert_in != NULL;
    }
    e->convert_in  = ss_make_sample((u32) e->src_w * e->src_h * 4);
    e->convert_out = ss_make_sample((u32) e->enc_w * e->enc_h * 3 / 2);
    return e->convert_in && e->convert_out;
}
static void ss_set_codec(IMFTransform* encoder, const GUID* key, VARTYPE type, u32 value) {
    ICodecAPI* codec = NULL;
    if (SUCCEEDED(IMFTransform_QueryInterface(encoder, &IID_ICodecAPI, (void**) &codec))) {
        VARIANT v;
        VariantInit(&v);
        V_VT(&v)  = type;
        V_UI4(&v) = value;
        ICodecAPI_SetValue(codec, key, &v);
        ICodecAPI_Release(codec);
    }
}
static u8 ss_configure_encoder(IMFTransform* encoder, u8 hardware) {
    ss_engine* e              = &g_engine;
    e->async                  = 0;
    IMFAttributes* attributes = NULL;
    if (hardware && SUCCEEDED(IMFTransform_GetAttributes(encoder, &attributes))) {
        UINT32 async = 0;
        IMFAttributes_GetUINT32(attributes, &MF_TRANSFORM_ASYNC, &async);
        if (async) {
            IMFAttributes_SetUINT32(attributes, &MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        }
        IMFAttributes_SetUINT32(attributes, &MF_LOW_LATENCY, TRUE);
        IMFAttributes_Release(attributes);
        e->async = async != 0;
    }
    if (e->gpu && FAILED(IMFTransform_ProcessMessage(encoder, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR) e->manager))) {
        return 0;
    }
    IMFMediaType* out = ss_video_type(&MFVideoFormat_H264, e->enc_w, e->enc_h);
    IMFMediaType_SetUINT32(out, &MF_MT_AVG_BITRATE, e->bitrate);
    IMFMediaType_SetUINT32(out, &MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
    HRESULT hr = IMFTransform_SetOutputType(encoder, 0, out, 0);
    if (FAILED(hr) && hardware) {
        IMFMediaType_DeleteItem(out, &MF_MT_MPEG2_PROFILE);
        hr = IMFTransform_SetOutputType(encoder, 0, out, 0);
    }
    IMFMediaType_Release(out);
    IMFMediaType* in = ss_video_type(&MFVideoFormat_NV12, e->enc_w, e->enc_h);
    u8            ok = SUCCEEDED(hr) && SUCCEEDED(IMFTransform_SetInputType(encoder, 0, in, 0));
    IMFMediaType_Release(in);
    if (!ok) {
        return 0;
    }
    ss_set_codec(encoder, &CODECAPI_AVEncCommonLowLatency, VT_BOOL, (u32) VARIANT_TRUE);
    ss_set_codec(encoder, &CODECAPI_AVEncCommonRateControlMode, VT_UI4, eAVEncCommonRateControlMode_CBR);
    ss_set_codec(encoder, &CODECAPI_AVEncCommonMeanBitRate, VT_UI4, e->bitrate);
    ss_set_codec(encoder, &CODECAPI_AVEncMPVGOPSize, VT_UI4, (u32) e->fps * SS_GOP_SECONDS);
    ss_set_codec(encoder, &CODECAPI_AVEncMPVDefaultBPictureCount, VT_UI4, SS_BFRAMES);
    if (e->async && FAILED(IMFTransform_QueryInterface(encoder, &IID_IMFMediaEventGenerator, (void**) &e->events))) {
        return 0;
    }
    MFT_OUTPUT_STREAM_INFO info = { 0 };
    IMFTransform_GetOutputStreamInfo(encoder, 0, &info);
    e->coded            = ss_make_sample(info.cbSize);
    e->encoder_provides = ss_provides_samples(encoder);
    IMFTransform_ProcessMessage(encoder, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(encoder, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    IMFMediaType* current = NULL;
    UINT32        size    = 0;
    e->sps_pps_size       = 0;
    if (SUCCEEDED(IMFTransform_GetOutputCurrentType(encoder, 0, &current))) {
        if (SUCCEEDED(IMFMediaType_GetBlob(current, &MF_MT_MPEG_SEQUENCE_HEADER, e->sps_pps, sizeof e->sps_pps, &size)) && size > 4 &&
            e->sps_pps[0] == 0 && e->sps_pps[1] == 0) {
            e->sps_pps_size = size;
        }
        IMFMediaType_Release(current);
    }
    return e->coded != NULL;
}
static void ss_free_encoder(void) {
    ss_engine* e = &g_engine;
    if (e->encoder && e->hardware) {
        IMFTransform_ProcessMessage(e->encoder, MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    SS_RELEASE(e->events);
    SS_RELEASE(e->encoder);
    SS_RELEASE(e->coded);
    if (e->activate) {
        IMFActivate_ShutdownObject(e->activate);
        SS_RELEASE(e->activate);
    }
    e->hardware = e->async = 0;
    e->need_input          = 0;
}
static u8 ss_init_hardware_encoder(void) {
    ss_engine*             e          = &g_engine;
    MFT_REGISTER_TYPE_INFO input_info = {
        MFMediaType_Video,
        MFVideoFormat_NV12,
    };
    MFT_REGISTER_TYPE_INFO output_info = {
        MFMediaType_Video,
        MFVideoFormat_H264,
    };
    IMFActivate** activates = NULL;
    UINT32        count     = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input_info, &output_info,
                         &activates, &count)) ||
        !activates) {
        return 0;
    }
    u8 found = 0;
    for (UINT32 i = 0; i < count; ++i) {
        if (!found && SUCCEEDED(IMFActivate_ActivateObject(activates[i], &IID_IMFTransform, (void**) &e->encoder)) && e->encoder) {
            if (ss_configure_encoder(e->encoder, 1)) {
                e->hardware = 1;
                e->activate = activates[i];
                IMFActivate_AddRef(e->activate);
                found = 1;
            } else {
                ss_free_encoder();
                IMFActivate_ShutdownObject(activates[i]);
            }
        }
        IMFActivate_Release(activates[i]);
    }
    CoTaskMemFree(activates);
    return found;
}
static u8 ss_init_encoder(void) {
    ss_engine* e = &g_engine;
    if (!e->config.software && ss_init_hardware_encoder()) {
        return 1;
    }
    if (SUCCEEDED(CoCreateInstance(&CLSID_CMSH264EncoderMFT, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void**) &e->encoder)) &&
        ss_configure_encoder(e->encoder, 0)) {
        return 1;
    }
    ss_free_encoder();
    return 0;
}
static void ss_free_pipeline(void) {
    ss_engine* e = &g_engine;
    ss_free_encoder();
    SS_RELEASE(e->convert);
    SS_RELEASE(e->convert_in);
    SS_RELEASE(e->convert_out);
    SS_RELEASE(e->clean_texture);
    SS_RELEASE(e->shown_texture);
    SS_RELEASE(e->manager);
    e->gpu = 0;
}
static u8 ss_init_pipeline(void) {
    ss_engine* e = &g_engine;
    if (!e->config.software && ss_init_gpu()) {
        if (ss_init_convert() && ss_init_hardware_encoder()) {
            return 1;
        }
        ss_free_pipeline();
    }
    return ss_init_convert() && ss_init_encoder();
}
static u8 ss_has_nal(const u8* data, u32 size, u32 type) {
    for (u32 i = 0; i + 4 < size; ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (u32) (data[i + 3] & 0x1F) == type) {
            return 1;
        }
    }
    return 0;
}
static u8 ss_convert(void) {
    ss_engine* e = &g_engine;
    if (FAILED(IMFTransform_ProcessInput(e->convert, 0, e->convert_in, 0))) {
        return 0;
    }
    u8 got = 0;
    for (i32 attempt = 0; attempt < SS_DRAIN_ATTEMPTS; ++attempt) {
        MFT_OUTPUT_DATA_BUFFER data = {
            .pSample = e->convert_provides ? NULL : e->convert_out,
        };
        DWORD status;
        if (FAILED(IMFTransform_ProcessOutput(e->convert, 0, 1, &data, &status))) {
            break;
        }
        SS_RELEASE(data.pEvents);
        if (e->convert_provides) {
            SS_RELEASE(e->convert_out);
            e->convert_out = data.pSample;
        }
        got = 1;
    }
    return got;
}
static void ss_emit_sample(IMFSample* sample) {
    ss_engine*      e          = &g_engine;
    IMFMediaBuffer* contiguous = NULL;
    BYTE*           data       = NULL;
    DWORD           length     = 0;
    LONGLONG        time       = 0;
    IMFSample_GetSampleTime(sample, &time);
    IMFSample_ConvertToContiguousBuffer(sample, &contiguous);
    IMFMediaBuffer_Lock(contiguous, &data, NULL, &length);
    u8* frame = (u8*) Arena_Push(&t_scratch, e->sps_pps_size + length);
    if (frame && length) {
        u32 timestamp = (u32) (time * SS_CLOCK_HZ / 10000000);
        if (e->last_timestamp && timestamp <= e->last_timestamp) {
            timestamp = e->last_timestamp + 1;
        }
        e->last_timestamp = timestamp;
        u32 prefix        = ss_has_nal(data, length, 5) && !ss_has_nal(data, length, 7) ? e->sps_pps_size : 0;
        memcpy(frame, e->sps_pps, prefix);
        memcpy(frame + prefix, data, length);
        stream_send_frame(frame, prefix + length, timestamp);
        ++e->frames;
        e->bytes += prefix + length;
    }
    IMFMediaBuffer_Unlock(contiguous);
    IMFMediaBuffer_Release(contiguous);
}
static u8 ss_read_output(void) {
    ss_engine*             e   = &g_engine;
    MFT_OUTPUT_DATA_BUFFER out = {
        .pSample = e->encoder_provides ? NULL : e->coded,
    };
    DWORD   status;
    HRESULT hr = IMFTransform_ProcessOutput(e->encoder, 0, 1, &out, &status);
    SS_RELEASE(out.pEvents);
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        IMFMediaType* type = NULL;
        if (SUCCEEDED(IMFTransform_GetOutputAvailableType(e->encoder, 0, 0, &type))) {
            IMFTransform_SetOutputType(e->encoder, 0, type, 0);
            IMFMediaType_Release(type);
        }
        if (e->encoder_provides) {
            SS_RELEASE(out.pSample);
        }
        return 1;
    }
    if (FAILED(hr) || !out.pSample) {
        return 0;
    }
    ss_emit_sample(out.pSample);
    if (e->encoder_provides) {
        SS_RELEASE(out.pSample);
    }
    return 1;
}
static void ss_pump_events(void) {
    ss_engine* e = &g_engine;
    while (1) {
        IMFMediaEvent* event = NULL;
        if (FAILED(IMFMediaEventGenerator_GetEvent(e->events, MF_EVENT_FLAG_NO_WAIT, &event)) || !event) {
            return;
        }
        MediaEventType type = MEUnknown;
        IMFMediaEvent_GetType(event, &type);
        IMFMediaEvent_Release(event);
        if (type == METransformNeedInput) {
            ++e->need_input;
        } else if (type == METransformHaveOutput) {
            u32 before = e->frames;
            for (i32 attempt = 0; attempt < SS_DRAIN_ATTEMPTS && e->frames == before && ss_read_output(); ++attempt) {
            }
        }
    }
}
static void ss_drop_provided_sample(void) {
    ss_engine* e = &g_engine;
    if (e->gpu) {
        SS_RELEASE(e->convert_out);
    }
}
static void ss_encode(u8 key_frame) {
    ss_engine* e = &g_engine;
    if (!e->gpu) {
        IMFMediaBuffer* buffer = NULL;
        BYTE*           bytes  = NULL;
        IMFSample_GetBufferByIndex(e->convert_in, 0, &buffer);
        IMFMediaBuffer_Lock(buffer, &bytes, NULL, NULL);
        memcpy(bytes, e->shown_bits, (u64) e->src_w * e->src_h * 4);
        IMFMediaBuffer_Unlock(buffer);
        IMFMediaBuffer_SetCurrentLength(buffer, (DWORD) e->src_w * e->src_h * 4);
        IMFMediaBuffer_Release(buffer);
    }
    LONGLONG duration = 10000000LL / e->fps;
    LONGLONG time     = (Os_NowMicroseconds() - e->start_us) * 10;
    // The converter gets an unbroken frame count: given gaps it tries to fill them with frames and stops accepting input.
    // The encoder gets the real capture time
    IMFSample_SetSampleTime(e->convert_in, (LONGLONG) e->converted++ * duration);
    IMFSample_SetSampleDuration(e->convert_in, duration);
    if (!ss_convert()) {
        return;
    }
    IMFSample_SetSampleTime(e->convert_out, time);
    IMFSample_SetSampleDuration(e->convert_out, duration);
    if (key_frame) {
        ss_set_codec(e->encoder, &CODECAPI_AVEncVideoForceKeyFrame, VT_UI4, 1);
    }
    if (!e->async) {
        if (SUCCEEDED(IMFTransform_ProcessInput(e->encoder, 0, e->convert_out, 0))) {
            for (i32 attempt = 0; attempt < SS_DRAIN_ATTEMPTS && ss_read_output(); ++attempt) {
            }
        }
        ss_drop_provided_sample();
        return;
    }
    ss_pump_events();
    i64 start = Os_NowMicroseconds();
    while (e->need_input == 0 && Os_NowMicroseconds() - start < 1000000 / e->fps) {
        Sleep(1);
        ss_pump_events();
    }
    u8 accepted = e->need_input > 0 && SUCCEEDED(IMFTransform_ProcessInput(e->encoder, 0, e->convert_out, 0));
    ss_drop_provided_sample();
    if (!accepted) {
        return;
    }
    --e->need_input;
    u32 before = e->frames;
    start      = Os_NowMicroseconds();
    ss_pump_events();
    while (e->frames == before && Os_NowMicroseconds() - start < SS_ASYNC_WAIT_MS * 1000) {
        Sleep(1);
        ss_pump_events();
    }
}
static void ss_check_stall(u32 frames_before) {
    ss_engine* e   = &g_engine;
    e->empty_ticks = e->frames == frames_before ? e->empty_ticks + 1 : 0;
    if (!e->hardware || e->empty_ticks < e->fps * SS_STALL_SECONDS) {
        return;
    }
    Log_Debug("The GPU encoder stopped producing video, switching to the software encoder");
    ss_free_pipeline();
    e->config.software = 1;
    e->empty_ticks     = 0;
    if (ss_init_pipeline()) {
        ss_request_key();
    } else {
        e->stop = 1;
    }
}
static void ss_tick(void) {
    ss_engine* e       = &g_engine;
    u8         grabbed = e->config.kind == SsKind_Screen ? ss_grab_screen(e->tick ? 0 : SS_DXGI_WAIT) : ss_grab_window();
    if (!grabbed && e->tick == 0) {
        return;
    }
    u8         key_frame = InterlockedExchange(&e->need_key, 0) != 0 || e->tick % (u32) (e->fps * SS_GOP_SECONDS) == 0;
    CURSORINFO cursor    = {
        sizeof cursor,
    };
    GetCursorInfo(&cursor);
    u8 moved     = cursor.ptScreenPos.x != e->cursor_at.x || cursor.ptScreenPos.y != e->cursor_at.y;
    e->cursor_at = cursor.ptScreenPos;
    // A window can't say whether it changed, so only a screen share idles
    if (e->config.kind != SsKind_Screen || e->changed || moved || key_frame || e->tick % (u32) (e->fps / SS_IDLE_FPS + 1) == 0) {
        ss_draw_cursor();
        u32 frames_before = e->frames;
        ss_encode(key_frame);
        ss_check_stall(frames_before);
        e->changed = 0;
    } else if (e->async) {
        ss_pump_events();
    }
    ++e->tick;
    i64 now = Os_NowMicroseconds();
    if (now - e->stats_us >= 1000000) {
        double seconds  = (double) (now - e->stats_us) / 1000000.0;
        g_ss_stats.fps  = e->frames / seconds;
        g_ss_stats.kbps = (double) e->bytes * 8.0 / seconds / 1000.0;
        e->frames       = 0;
        e->bytes        = 0;
        e->stats_us     = now;
    }
}
//~ Lifetime
static u8 ss_setup(void) {
    ss_engine* e = &g_engine;
    if (e->config.kind == SsKind_Screen) {
        e->rect    = e->config.screen;
        e->monitor = MonitorFromRect(&e->rect, MONITOR_DEFAULTTONULL);
    } else if (!IsWindow(e->config.window) || !GetWindowRect(e->config.window, &e->rect)) {
        return ss_fail(L"That window is no longer available.");
    } else if (IsIconic(e->config.window)) {
        return ss_fail(L"That window is minimized. Restore it and try again.");
    }
    e->src_w = e->rect.right - e->rect.left;
    e->src_h = e->rect.bottom - e->rect.top;
    if (e->src_w <= 0 || e->src_h <= 0) {
        return ss_fail(L"Couldn't read the size of that source.");
    }
    if (e->config.kind == SsKind_Screen && (!e->monitor || !ss_init_duplication())) {
        return ss_fail(L"Couldn't capture that screen.");
    }
    e->fps = (i32) (e->config.fps < SS_MIN_FPS ? SS_MIN_FPS : e->config.fps);
    ss_output_size(&e->config, e->src_w, e->src_h);
    e->bitrate   = ss_bitrate();
    e->clean_bmp = ss_create_dib(&e->clean_dc, e->src_w, e->src_h, &e->clean_bits);
    e->shown_bmp = ss_create_dib(&e->shown_dc, e->src_w, e->src_h, &e->shown_bits);
    if (e->config.kind == SsKind_Application && !e->config.software) {
        ss_make_device(NULL);
    }
    if (!e->clean_bmp || !e->shown_bmp || !ss_init_pipeline()) {
        return ss_fail(L"Couldn't start the video encoder.");
    }
    e->start_us = e->stats_us = Os_NowMicroseconds();
    e->need_key               = 1;
    return 1;
}
static void ss_teardown(void) {
    ss_engine* e = &g_engine;
    ss_free_pipeline();
    SS_RELEASE(e->duplication);
    SS_RELEASE(e->staging);
    SS_RELEASE(e->context);
    SS_RELEASE(e->device);
    DeleteDC(e->clean_dc);
    DeleteDC(e->shown_dc);
    DeleteObject(e->clean_bmp);
    DeleteObject(e->shown_bmp);
    Arena_Release(&t_scratch);
}
static DWORD WINAPI ss_thread(LPVOID param) {
    Unreferenced(param);
    ss_engine* e = &g_engine;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    timeBeginPeriod(1);
    e->started = ss_setup();
    SetEvent(e->ready);
    i64 next = Os_NowMicroseconds();
    while (e->started && !e->stop) {
        Arena_PopTo(&t_scratch, 0);
        ss_tick();
        next += 1000000 / e->fps;
        i64 wait = next - Os_NowMicroseconds();
        if (wait > 0) {
            Sleep((DWORD) (wait / 1000));
        } else if (wait < -2000000 / e->fps) {
            next = Os_NowMicroseconds();
        }
    }
    ss_teardown();
    timeEndPeriod(1);
    MFShutdown();
    CoUninitialize();
    return 0;
}
static void ss_end(void) {
    if (g_engine.thread) {
        Log_Debug("Screenshare stop");
        InterlockedExchange(&g_engine.stop, 1);
        WaitForSingleObject(g_engine.thread, SS_STOP_WAIT);
        CloseHandle(g_engine.thread);
        CloseHandle(g_engine.ready);
        g_engine.thread = NULL;
        g_engine.ready  = NULL;
    }
    g_ss_active = 0;
    go_live_end();
}
static u8 ss_begin(const ss_config* config) {
    if (g_ss_active || g_engine.thread) {
        ss_end();
    }
    g_ss_error[0] = 0;
    memset(&g_engine, 0, sizeof g_engine);
    memset(&g_ss_stats, 0, sizeof g_ss_stats);
    g_engine.config = *config;
    g_engine.ready  = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_engine.thread = CreateThread(NULL, 0, ss_thread, NULL, 0, NULL);
    if (!g_engine.thread || !g_engine.ready) {
        return ss_fail(L"Couldn't start the capture thread.");
    }
    WaitForSingleObject(g_engine.ready, SS_START_WAIT);
    if (!g_engine.started || !go_live_begin(g_engine.enc_w, g_engine.enc_h, g_engine.fps, g_engine.bitrate)) {
        ss_end();
        return g_ss_error[0] ? 0 : ss_fail(L"Couldn't start sharing.");
    }
    g_ss_active = 1;
    Log_Debug("Screenshare start: %dx%d %d fps, %u kbit/s, %s encoder", g_engine.enc_w, g_engine.enc_h, g_engine.fps, g_engine.bitrate / 1000,
              g_engine.hardware ? "GPU" : "software");
    return 1;
}

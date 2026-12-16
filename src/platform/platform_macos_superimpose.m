/* スーパーインポーズ背景の他ウィンドウ取り込み（macOS、ScreenCaptureKit版）。
 *
 * SCStream で対象ウィンドウ単体を継続キャプチャし、最新フレームを
 * バッファに保持する方式。ScreenCaptureKit は macOS 12.3 以降。
 * 画面収録の許可が無いとウィンドウ一覧が取得できず、撮影もできない
 * （システム設定 > プライバシーとセキュリティ > 画面収録）。
 * 自プロセスのウィンドウは合成結果のフィードバックを避けるため対象外。
 * ARC 無効ビルドのため、オブジェクトは明示的に release する。
 *
 * CGWindowListCreateImage 版との違い: あちらは毎フレーム同期撮影する
 * pull 型で、こちらは変化があったときだけフレームが届く push 型。
 * 呼び出し側の pull 型 API に合わせるため、受信スレッドで最新フレームを
 * 二重バッファに複写し、pal_si_capture_frame はそれを返すだけにする。 */
#import <Cocoa/Cocoa.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include "platform/platform_superimpose.h"
#include "platform/platform.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

@interface PalSiStreamOutput : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    SCStream *stream;
    pthread_mutex_t mutex;
    uint8_t *pixels[2]; /* 受信側が書く側と、呼び出し側へ渡す側 */
    size_t pixels_cap[2];
    int w, h;
    int write_index;
    int has_frame;
    int stopped;
}
@end

@implementation PalSiStreamOutput

- (void)stream:(SCStream *)aStream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)aStream;
    if (type != SCStreamOutputTypeScreen)
        return;
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!image)
        return;
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    size_t fw = CVPixelBufferGetWidth(image);
    size_t fh = CVPixelBufferGetHeight(image);
    size_t src_pitch = CVPixelBufferGetBytesPerRow(image);
    const uint8_t *src = (const uint8_t *)CVPixelBufferGetBaseAddress(image);
    if (src && fw > 0 && fh > 0) {
        pthread_mutex_lock(&mutex);
        int idx = write_index;
        size_t need = fw * fh * 4;
        if (need > pixels_cap[idx]) {
            uint8_t *buf = (uint8_t *)realloc(pixels[idx], need);
            if (buf) {
                pixels[idx] = buf;
                pixels_cap[idx] = need;
            }
        }
        if (pixels[idx] && pixels_cap[idx] >= need) {
            for (size_t y = 0; y < fh; y++)
                memcpy(pixels[idx] + y * fw * 4, src + y * src_pitch, fw * 4);
            self->w = (int)fw;
            self->h = (int)fh;
            has_frame = 1;
            write_index = 1 - idx; /* 次回はもう一方へ書く */
        }
        pthread_mutex_unlock(&mutex);
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}

- (void)stream:(SCStream *)aStream didStopWithError:(NSError *)error {
    (void)aStream;
    (void)error;
    pthread_mutex_lock(&mutex);
    stopped = 1; /* ウィンドウが閉じた等。以後 frame は失敗を返す */
    pthread_mutex_unlock(&mutex);
}

@end

struct pal_si_capture {
    PalSiStreamOutput *output;
};

/* SCShareableContent を同期的に取得する（完了まで最大5秒待つ）。 */
static SCShareableContent *si_shareable_content(void) {
    __block SCShareableContent *result = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [SCShareableContent
        getShareableContentWithCompletionHandler:^(SCShareableContent *content,
                                                   NSError *error) {
          if (!error)
              result = [content retain];
          dispatch_semaphore_signal(sem);
        }];
    dispatch_semaphore_wait(
        sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    dispatch_release(sem);
    return result; /* 呼び出し側が release する */
}

/* ウィンドウ一覧からタイトル（または所有アプリ名）の部分一致で探す。
 * needle が NULL の場合は候補をログに出すだけ。 */
static SCWindow *si_find_window(SCShareableContent *content, NSString *needle) {
    SCWindow *found = nil;
    int shown = 0;
    for (SCWindow *window in content.windows) {
        if (!window.isOnScreen || window.windowLayer != 0)
            continue; /* 通常ウィンドウのみ */
        if (window.owningApplication.processID == (pid_t)getpid())
            continue; /* 自ウィンドウは対象外 */
        NSString *name = window.title;
        NSString *owner = window.owningApplication.applicationName;
        if (needle) {
            if ((name && [name containsString:needle]) ||
                (owner && [owner containsString:needle])) {
                found = window;
                break;
            }
        } else if (shown < 30 && name && [name length] > 0) {
            if (owner)
                pal_log("superimpose:   候補: %s (%s)\n", [name UTF8String],
                        [owner UTF8String]);
            else
                pal_log("superimpose:   候補: %s\n", [name UTF8String]);
            shown++;
        }
    }
    return found;
}

pal_si_capture_t *pal_si_capture_open(const char *title_substring, int log_candidates) {
    if (@available(macOS 12.3, *)) {
    } else {
        if (log_candidates)
            pal_log("superimpose: ScreenCaptureKit は macOS 12.3 以降が必要です\n");
        return NULL;
    }
    SCShareableContent *content = si_shareable_content();
    if (!content) {
        if (log_candidates)
            pal_log("superimpose: ウィンドウ一覧が取得できません。画面収録の許可"
                    "（システム設定 > プライバシーとセキュリティ > 画面収録）を"
                    "確認してください\n");
        return NULL;
    }
    NSString *needle = [NSString stringWithUTF8String:title_substring];
    SCWindow *window = si_find_window(content, needle);
    if (!window) {
        if (log_candidates) {
            pal_log("superimpose: タイトルに「%s」を含むウィンドウが見つかりません\n",
                    title_substring);
            si_find_window(content, nil);
        }
        [content release];
        return NULL;
    }
    SCContentFilter *filter =
        [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
    SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
    /* 画素寸法はウィンドウのポイント寸法 × スケール。pointPixelScale は
     * macOS 14 以降なので、それ以前は画面の backingScaleFactor で代用する。 */
    CGFloat scale = 1.0;
    if (@available(macOS 14.0, *))
        scale = filter.pointPixelScale;
    else
        scale = [NSScreen mainScreen].backingScaleFactor;
    config.width = (size_t)(window.frame.size.width * scale);
    config.height = (size_t)(window.frame.size.height * scale);
    config.pixelFormat = kCVPixelFormatType_32BGRA;
    config.showsCursor = NO;
    config.minimumFrameInterval = CMTimeMake(1, 60);
    config.queueDepth = 3;

    PalSiStreamOutput *output = [[PalSiStreamOutput alloc] init];
    pthread_mutex_init(&output->mutex, NULL);
    SCStream *stream = [[SCStream alloc] initWithFilter:filter
                                          configuration:config
                                               delegate:output];
    output->stream = stream;
    dispatch_queue_t queue =
        dispatch_queue_create("ix68k.superimpose.capture", DISPATCH_QUEUE_SERIAL);
    NSError *error = nil;
    [stream addStreamOutput:output
                       type:SCStreamOutputTypeScreen
         sampleHandlerQueue:queue
                      error:&error];
    dispatch_release(queue);
    [filter release];
    [config release];
    [content release];
    if (error) {
        pal_log("superimpose: キャプチャ開始に失敗しました: %s\n",
                [[error localizedDescription] UTF8String]);
        pal_si_capture_t *tmp =
            (pal_si_capture_t *)calloc(1, sizeof(*tmp));
        tmp->output = output;
        pal_si_capture_close(tmp);
        return NULL;
    }
    __block NSError *start_error = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [stream startCaptureWithCompletionHandler:^(NSError *err) {
      start_error = [err retain];
      dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(
        sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    dispatch_release(sem);
    if (start_error) {
        pal_log("superimpose: キャプチャ開始に失敗しました: %s\n",
                [[start_error localizedDescription] UTF8String]);
        [start_error release];
        pal_si_capture_t *tmp =
            (pal_si_capture_t *)calloc(1, sizeof(*tmp));
        tmp->output = output;
        pal_si_capture_close(tmp);
        return NULL;
    }
    pal_si_capture_t *cap = (pal_si_capture_t *)calloc(1, sizeof(*cap));
    if (!cap)
        return NULL;
    cap->output = output;
    pal_log("superimpose: 背景ウィンドウを取り込みます: %s\n", title_substring);
    return cap;
}

int pal_si_capture_frame(pal_si_capture_t *cap, const uint8_t **out_pixels,
                         int *out_w, int *out_h, int *out_pitch,
                         pal_si_pixfmt_t *out_fmt) {
    PalSiStreamOutput *output = cap->output;
    pthread_mutex_lock(&output->mutex);
    if (!output->has_frame || output->stopped) {
        pthread_mutex_unlock(&output->mutex);
        return 0;
    }
    /* 渡すのは受信側が次に書かない方（write_index の反対側）。 */
    int idx = 1 - output->write_index;
    *out_pixels = output->pixels[idx];
    *out_w = output->w;
    *out_h = output->h;
    *out_pitch = output->w * 4;
    *out_fmt = PAL_SI_PIXFMT_ARGB8888; /* 32BGRA はメモリ順 B,G,R,A */
    pthread_mutex_unlock(&output->mutex);
    return 1;
}

void pal_si_capture_close(pal_si_capture_t *cap) {
    if (!cap)
        return;
    PalSiStreamOutput *output = cap->output;
    if (output) {
        if (output->stream) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            [output->stream stopCaptureWithCompletionHandler:^(NSError *err) {
              (void)err;
              dispatch_semaphore_signal(sem);
            }];
            dispatch_semaphore_wait(
                sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
            dispatch_release(sem);
            [output->stream release];
        }
        free(output->pixels[0]);
        free(output->pixels[1]);
        pthread_mutex_destroy(&output->mutex);
        [output release];
    }
    free(cap);
}

#pragma once

#include <stdint.h>

/* スーパーインポーズの背景用に他ウィンドウを取り込む、プラットフォーム層
 * 内部の API。platform_sdl3.c からだけ使う。実装は OS ごと:
 *   Linux:   platform_linux_superimpose.c（X11 + XComposite）
 *   Windows: platform_win_superimpose.c（PrintWindow）
 *   macOS:   platform_macos_superimpose.m（CGWindowListCreateImage）
 * 取り込み方式の詳細と制約は各実装ファイルの冒頭コメントを参照。 */

typedef enum {
    /* uint32_t 値 0xAARRGGBB（リトルエンディアンではメモリ順 B,G,R,A）。
     * X11 標準マスク・Windows DIB・マックの 32Little コンテキストは
     * いずれもこの並びになる。 */
    PAL_SI_PIXFMT_ARGB8888 = 0,
    PAL_SI_PIXFMT_BGRA8888, /* uint32_t 値 0xBBGGRRAA */
} pal_si_pixfmt_t;

typedef struct pal_si_capture pal_si_capture_t;

/* タイトル（部分一致、UTF-8）でウィンドウを探して開く。
 * 見つからない場合は NULL を返す。log_candidates が真なら候補タイトルを
 * pal_log() に出す（定期的な探し直しではログを埋めないよう偽で呼ぶ）。 */
pal_si_capture_t *pal_si_capture_open(const char *title_substring, int log_candidates);

/* 最新フレームを取得する。成功時 1 を返し、out_* に画素バッファ
 * （キャプチャ側所有。次回呼び出しまで有効）と寸法・ピッチ・形式を入れる。
 * ウィンドウが消えた・取得できない場合は 0（前フレームの保持は呼び出し側）。 */
int pal_si_capture_frame(pal_si_capture_t *cap, const uint8_t **out_pixels, int *out_w,
                         int *out_h, int *out_pitch, pal_si_pixfmt_t *out_fmt);

void pal_si_capture_close(pal_si_capture_t *cap);

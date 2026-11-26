#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>
#include <fat.h>
#include <stdio.h>
#include <stdbool.h>
#include <unistd.h>
#include <dirent.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <sys/stat.h>

// --- 通信先・音声バッファサイズ ---
#define GC_PORT 1 // GCコンポート2
#define PCM_BUFFER_SIZE 8192u
#define PCM_WORD_SIZE 4u
#define PCM_WORD_COUNT (PCM_BUFFER_SIZE / PCM_WORD_SIZE)

#define SI_TRANSFER_DELAY_US 50 // 短すぎるとGBA側でデータの取りこぼしが発生する可能性あり
#define SI_TRANSFER_TIMEOUT_MS 500u // SI転送完了通知の最大待機時間
#define GBA_COMMAND_DELAY_US  5000u // GBA側のコマンド処理・応答準備時間
#define GBA_BUFFER_FREE_TIMEOUT_MS 1600u // GBA側の音声バッファ解放通知の最大待機時間

#define MUSIC_DIR "sd:/sounds"
#define MAX_SOUNDS 128
#define NAME_SIZE 256
#define PAGE_SIZE 12

// 独自コマンド
#define CODE_BE(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define CODE_LE(a, b, c, d) CODE_BE(d, c, b, a)

#define START_A CODE_BE('S', 'T', 'A', 'A')
#define START_B CODE_BE('S', 'T', 'A', 'B')
#define HASH_A CODE_BE('H', 'A', 'S', 'A')
#define HASH_B CODE_BE('H', 'A', 'S', 'B')
#define COMMIT_A CODE_BE('K', 'O', 'F', 'A')
#define COMMIT_B CODE_BE('K', 'O', 'F', 'B')
#define PLAY CODE_LE('P', 'L', 'A', 'Y')
#define STOP CODE_LE('S', 'T', 'O', 'P')

#define FREE_A 0xF00A0000u
#define FREE_B 0xF00B0000u
#define READY_A (0xC0000000u | PCM_WORD_COUNT)
#define READY_B (0xC0010000u | PCM_WORD_COUNT)
#define UNDERRUN CODE_BE('E', 'R', 'R', '!')
#define BAD_CMD CODE_BE('B', 'A', 'D', '!')

#define JOYBUS_GBA_DEVICE_ID 0x0004 // GBA識別ID https://hitmen.c02.at/files/yagcd/yagcd/chap9.html

#define STRICT_HASH_CHECK false // ハッシュ不一致でも再生を続ける
#define FNV_OFFSET_BASIS 2166136261u
#define FNV_PRIME 16777619u

// 転送開始失敗を区別できるようにする。
typedef enum TransferResult
{
    TRANSFER_OK = 0,            // SI転送完了・エラーなし
    TRANSFER_START_FAILED = -1, // SI_Transfer()で転送を開始できない
    TRANSFER_TIMEOUT = -2,      // 完了通知がタイムアウト以内に来ない
    TRANSFER_SI_ERROR = -3,     // SI転送完了時にエラーが報告された
    TRANSFER_LINK_DISABLED = -4 // 以前のタイムアウトにより再転送禁止
} TransferResult;

// JoyBusのハードウェアコマンド
typedef enum JoyBusHardwareCommand
{
    JOYBUS_HW_STATUS = 0x00,
    JOYBUS_HW_READ = 0x14,
    JOYBUS_HW_WRITE = 0x15,
    JOYBUS_HW_RESET = 0xFF
} JoyBusHardwareCommand;

// JoyBusハードウェアコマンドの結果
typedef enum JoyCommandResult
{
    JOY_COMMAND_OK = 0,               // 通信成功・期待した応答を確認
    JOY_COMMAND_TRANSFER_FAILED = -1, // SI転送に失敗した
    JOY_COMMAND_UNEXPECTED_REPLY = -2 // GBAからの応答内容が期待と異なる
} JoyCommandResult;

// 再生関数の終了理由
typedef enum PlaySongResult
{
    PLAY_SONG_RETURN_TO_MENU = 0, // 選曲画面へ戻る
    PLAY_SONG_EXIT_APP = 1,       // アプリ終了
    PLAY_SONG_FAILED = -1,        // 通常の再生・通信エラー
    PLAY_SONG_SI_TIMEOUT = -2     // SI転送がタイムアウト（バッファ再利用不可）
} PlaySongResult;

// 停止操作の種類
typedef enum UserStopAction
{
    USER_STOP_NONE = 0,    // 再生を継続する
    USER_STOP_TO_MENU = 1, // Bボタン：選曲画面に戻る
    USER_STOP_EXIT_APP = 2 // HOME/START：アプリを終了する
} UserStopAction;

// Wii側の共有状態（唯一のグローバル変数）
typedef struct GlobalContext
{
    // SDから読み込むPCMの1バンク分（GBA側のA/Bとは別）
    uint8_t pcm[PCM_BUFFER_SIZE] __attribute__((aligned(32)));

    // SI_Transferが使用する共有送受信バッファ
    uint8_t tx[32] __attribute__((aligned(32)));
    uint8_t rx[32] __attribute__((aligned(32)));

    // 転送完了・結果フラグ系
    volatile int isSiTransferCompleted;
    volatile uint32_t si_error;
    volatile int link_timed_out;

    // メニューに表示するPCMファイル名の一覧
    char sound_names[MAX_SOUNDS][NAME_SIZE];
} GlobalContext;
static GlobalContext globalContext;

static JoyCommandResult joy_command(JoyBusHardwareCommand command);
static int send_bank(FILE *fp, uint32_t bank_id, uint32_t *elapsed_ms);
static int play_gba_sound(void);
static int stop_gba_sound(void);
static int wait_reply(uint32_t expected, uint32_t timeout_ms);

static void clear_console(void)
{
    printf("\x1b[2J\x1b[H");
}

static void exit_app(void)
{
    exit(EXIT_SUCCESS);
}

static bool is_pcm_extension(const char *name)
{
    size_t len = strlen(name);
    if (len < 4)
    {
        return false;
    }
    const char *end = name + len - 4;
    return end[0] == '.' && tolower((uint8_t)end[1]) == 'p' && tolower((uint8_t)end[2]) == 'c' && tolower((uint8_t)end[3]) == 'm';
}

static int name_compare(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static inline uint32_t read_uint32_t_le(const uint8_t *p)
{
    // GBAはlittle(Arm)/Wiiはbig(PowerPC)
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t read_uint16_t_be(const uint8_t *p)
{
    // GBAはlittle(Arm)/Wiiはbig(PowerPC)
    return ((uint16_t)p[0] << 8) | p[1];
}

static inline void write_uint32_t_le(uint8_t *p, uint32_t value)
{
    // GBAはlittle(Arm)/Wiiはbig(PowerPC)
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

// SI転送完了時に呼ばれるコールバック（isSiTransferCompleted更新）
static void si_callback(s32 channel, uint32_t result)
{
    globalContext.si_error = result;
    globalContext.isSiTransferCompleted = 1;
    (void)channel;
}

// SI転送を1回実行して完了まで待つ　※SI転送完了はGBA側の取得完了を保証するものではない
static TransferResult transfer(int out_len, int in_len)
{
    // 前回タイムアウトした場合、未完了のSIバッファを再利用しない
    if (globalContext.link_timed_out)
    {
        return TRANSFER_LINK_DISABLED;
    }

    // 前回の転送結果のリセット
    globalContext.isSiTransferCompleted = 0;
    globalContext.si_error = 0;

    // 転送を予約
    if (!SI_Transfer(GC_PORT, globalContext.tx, out_len, globalContext.rx, in_len, si_callback, SI_TRANSFER_DELAY_US))
    {
        return TRANSFER_START_FAILED;
    }

    u64 start_time = gettime();
    while (!globalContext.isSiTransferCompleted)
    {
        // コールバックで更新されるのを待つ
        if (ticks_to_millisecs(gettime() - start_time) > SI_TRANSFER_TIMEOUT_MS)
        {
            globalContext.link_timed_out = 1;
            return TRANSFER_TIMEOUT;
        }
    }

    if (globalContext.si_error != 0)
    {
        return TRANSFER_SI_ERROR;
    }

    return TRANSFER_OK;
}

// JoyBusのハードウェアコマンドを1バイト送信し、3バイトの応答を受け取る
static JoyCommandResult joy_command(JoyBusHardwareCommand command)
{
    globalContext.tx[0] = (uint8_t)command;

    const TransferResult transferResult = transfer(1, 3);
    const bool isTransferSuccessful = (transferResult == TRANSFER_OK);
    if (!isTransferSuccessful)
    {
        return JOY_COMMAND_TRANSFER_FAILED;
    }

    // 接続デバイスはGBA
    if (read_uint16_t_be(globalContext.rx) != JOYBUS_GBA_DEVICE_ID)
    {
        return JOY_COMMAND_UNEXPECTED_REPLY;
    }

    return JOY_COMMAND_OK;
}

static TransferResult write_word(uint32_t value)
{
    globalContext.tx[0] = JOYBUS_HW_WRITE;
    write_uint32_t_le(&globalContext.tx[1], value);
    return transfer(5, 1);
}

static int read_word(uint32_t *value)
{
    globalContext.tx[0] = JOYBUS_HW_READ;
    if (transfer(1, 5) != TRANSFER_OK)
    {
        return 0;
    }

    *value = read_uint32_t_le(globalContext.rx);
    return 1;
}

// 再生処理のエラー戻り値を、リンクのタイムアウト状態から決める。
static PlaySongResult get_play_song_error_result(void)
{
    const bool hasLinkTimedOut = (globalContext.link_timed_out != 0);
    if (hasLinkTimedOut)
    {
        return PLAY_SONG_SI_TIMEOUT;
    }
    return PLAY_SONG_FAILED;
}

static PlaySongResult play_song_error(FILE *fp)
{
    if (!globalContext.link_timed_out)
    {
        (void)joy_command(JOYBUS_HW_RESET);
    }

    fclose(fp);
    return get_play_song_error_result();
}

static UserStopAction user_stop(void)
{
    WPAD_ScanPads();
    PAD_ScanPads();
    if ((WPAD_ButtonsHeld(0) & WPAD_BUTTON_HOME) || (PAD_ButtonsHeld(0) & PAD_BUTTON_START))
    {
        return USER_STOP_EXIT_APP;
    }

    if ((WPAD_ButtonsHeld(0) & WPAD_BUTTON_B) || (PAD_ButtonsHeld(0) & PAD_BUTTON_B))
    {
        return USER_STOP_TO_MENU;
    }

    return USER_STOP_NONE;
}

// PCMファイルをGBAで再生する
static PlaySongResult play_song(const char *path)
{
    clear_console();
    printf("Playing: %s\n", path);
    printf("8192Hz signed 8-bit mono / GBA GC port 2\n");
    printf("B: stop and select another | HOME/START: exit\n\n");

    FILE *fp = fopen(path, "rb");
    if (!fp)
    {
        printf("ERROR: cannot open file\n");
        return PLAY_SONG_FAILED;
    }
    if (fseek(fp, 0, SEEK_END) || ftell(fp) <= 0)
    {
        printf("ERROR: empty or unreadable PCM file\n");
        fclose(fp);
        return PLAY_SONG_FAILED;
    }
    rewind(fp);

    // GBAの状態を確認
    const JoyCommandResult statusResult = joy_command(JOYBUS_HW_STATUS);
    if (statusResult != JOY_COMMAND_OK)
    {
        printf("ERROR: JoyBus status/reset\n");
        fclose(fp);
        return get_play_song_error_result();
    }

    // GBAの状態をリセット
    const JoyCommandResult resetResult = joy_command(JOYBUS_HW_RESET);
    if (resetResult != JOY_COMMAND_OK)
    {
        printf("ERROR: JoyBus status/reset\n");
        fclose(fp);
        return get_play_song_error_result();
    }

    usleep(10000);

    uint32_t transfer_ms = 0;
    // 再生前にA/Bの両方バッファをを埋める
    if (!send_bank(fp, 0, &transfer_ms) || !send_bank(fp, 1, &transfer_ms))
    {
        printf("ERROR: preload A/B failed\n");
        return play_song_error(fp);
    }

    // 再生開始を要求する
    printf("A/B loaded. Starting playback...\n");
    if (!play_gba_sound())
    {
        return play_song_error(fp);
    }

    uint32_t bank = 0;        // 最初はAから
    uint32_t blocks_sent = 2; // 最初はABどっちもReady
    UserStopAction stopAction = USER_STOP_NONE;

    // 再生中のダブルバッファ更新
    while (1)
    {
        // FREEを通知を待つ（タイムアウトあり）
        if (!wait_reply(bank ? FREE_B : FREE_A, GBA_BUFFER_FREE_TIMEOUT_MS))
        {
            printf("ERROR: buffer wait\n");
            return play_song_error(fp);
        }

        // バッファ補充の区切りで停止入力を受け付ける
        stopAction = user_stop();
        if (stopAction != USER_STOP_NONE)
        {
            break;
        }

        // 空いたバッファへPCMを転送
        if (!send_bank(fp, bank, &transfer_ms))
        {
            printf("ERROR: refill bank %u\n", bank);
            return play_song_error(fp);
        }

        // 表示
        ++blocks_sent;
        if (blocks_sent % 10 == 0)
        {
            printf("Sent %u KiB, last 8KiB: %lu ms\n", blocks_sent * 8, (unsigned long)transfer_ms);
        }

        bank ^= 1;
    }

    // GBA側を停止
    if (!globalContext.link_timed_out)
    {
        if (!stop_gba_sound())
        {
            printf("ERROR: GBA STOP failed\n");
            return play_song_error(fp);
        }
    }
    else
    {
        printf("ERROR: SI link timed out\n");
        return play_song_error(fp);
    }
    printf("Stopped normally. Total sent: %u KiB\n", blocks_sent * 8u);

    fclose(fp);
    if (stopAction == USER_STOP_EXIT_APP)
    {
        return PLAY_SONG_EXIT_APP;
    }

    return PLAY_SONG_RETURN_TO_MENU;
}

// GBAから期待する応答が来るまで待つ
static int wait_reply(uint32_t expected, uint32_t timeout_ms)
{
    u64 start_time = gettime();
    uint32_t data = 0;
    while (1)
    {
        if (!read_word(&data))
        {
            return 0;
        }

        if (data == expected)
        {
            return 1;
        }

        if (data == UNDERRUN || data == BAD_CMD)
        {
            printf("GBA error: %08lX\n", (unsigned long)data);
            return 0;
        }

        uint32_t elapsed_time_ms = ticks_to_millisecs(gettime() - start_time);
        if (elapsed_time_ms > timeout_ms)
        {
            printf("Timeout: got %08lX want %08lX\n", (unsigned long)data, (unsigned long)expected);
            return 0;
        }

        // 2ms休んでから再度ループ
        usleep(2000);
    }
}

// コマンドを送信してGBAが同じ32bit値を返えすのを確認
static int send_and_ack(uint32_t cmd)
{
    uint32_t reply = 0;
    if (write_word(cmd) != TRANSFER_OK)
    {
        return 0;
    }
    usleep(GBA_COMMAND_DELAY_US);
    if (!read_word(&reply) || !(reply == cmd))
    {
        printf("ACK failure cmd=%08lX got=%08lX\n", (unsigned long)cmd, (unsigned long)reply);
        return 0;
    }
    return 1;
}

// PCMファイルから必ず8KiB読み込む。EOFに達したら先頭から続きを埋める。
// 音声の終端で止まらず同じPCMファイルを繰り返して再生する（ループ再生のため）
static int read_pcm(FILE *fp)
{
    uint32_t have = 0;
    while (have < PCM_BUFFER_SIZE)
    {
        size_t n = fread(globalContext.pcm + have, 1, PCM_BUFFER_SIZE - have, fp);
        have += (uint32_t)n;
        if (have == PCM_BUFFER_SIZE)
            break;
        if (ferror(fp))
            return 0;
        rewind(fp);
    }
    return 1;
}

static int begin_gba_audio_bank_receive(uint32_t bank_id)
{
    uint32_t start = bank_id ? START_B : START_A;
    return send_and_ack(start);
}

// GBAのPCM受信完了を待つ
static int wait_gba_audio_bank_ready(uint32_t bank_id)
{
    uint32_t ready = bank_id ? READY_B : READY_A;
    return wait_reply(ready, 300);
}

// GBAから指定バッファのハッシュ値を取得する
static int get_gba_audio_bank_hash(uint32_t bank_id, uint32_t *hash)
{
    uint32_t hash_cmd = bank_id ? HASH_B : HASH_A;
    if (write_word(hash_cmd) != TRANSFER_OK)
    {
        return 0;
    }
    usleep(GBA_COMMAND_DELAY_US);
    return read_word(hash);
}

// GBAの指定バッファを再生可能にする
static int commit_gba_audio_bank(uint32_t bank_id)
{
    uint32_t commit = bank_id ? COMMIT_B : COMMIT_A;
    return send_and_ack(commit);
}

static int play_gba_sound()
{
    return send_and_ack(PLAY);
}

static int stop_gba_sound()
{
    return send_and_ack(STOP);
}

// GBAの指定音声バッファに8192バイト（2048ワード）を送信する。
// SD読み込み → START → PCM送信 → READY → HASH照合 → COMMIT。
static int send_bank(FILE *fp, uint32_t bank_id, uint32_t *elapsed_ms)
{
    // Wii側のPCMバッファに次の1秒分の音声を読み込む
    if (!read_pcm(fp))
    {
        return 0;
    }

    // GBA側の指定バッファへのPCM受信を開始させる
    if (!begin_gba_audio_bank_receive(bank_id))
    {
        return 0;
    }

    // ハッシュ計算(GBA側同じ方法)
    uint32_t hash = FNV_OFFSET_BASIS;
    u64 start_time = gettime();
    for (uint32_t i = 0; i < PCM_WORD_COUNT; ++i)
    {
        uint8_t *p = globalContext.pcm + i * PCM_WORD_SIZE;
        uint32_t value = read_uint32_t_le(p);
        if (write_word(value) != TRANSFER_OK)
        {
            printf("Write error bank %u at word %u\n", bank_id, i);
            return 0;
        }
        hash = (hash ^ value) * FNV_PRIME;
    }

    // PCMデータのみの送信所要時間を記録する。
    *elapsed_ms = (uint32_t)ticks_to_millisecs(gettime() - start_time);

    // GBAがワードを取り込み終えるまで待機する。
    if (!wait_gba_audio_bank_ready(bank_id))
    {
        return 0;
    }

    // GBA側で計算したハッシュ値を取得
    uint32_t actual_hash = 0;
    if (!get_gba_audio_bank_hash(bank_id, &actual_hash))
    {
        return 0;
    }

    // Wii側とGBA側のハッシュ値を照合
    if (actual_hash != hash)
    {
        printf("Hash mismatch bank %u: %08lX/%08lX\n", bank_id, (unsigned long)hash, (unsigned long)actual_hash);
        if (STRICT_HASH_CHECK)
        {
            // ハッシュ不一致なら停止する
            return 0;
        }
    }

    // GBAのバッファを再生可能(BUF_READY)にする
    if (!commit_gba_audio_bank(bank_id))
    {
        return 0;
    }

    return 1;
}

// sd:/sounds/の中から空でない通常のPCMファイルを最大MAX_SOUNDS件取得する
static int scan_sounds(void)
{
    DIR *dir = opendir(MUSIC_DIR);
    if (!dir)
    {
        return -1;
    }

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < MAX_SOUNDS)
    {
        const char *name = entry->d_name;
        if (!is_pcm_extension(name) || strlen(name) >= NAME_SIZE)
        {
            continue;
        }

        char path[sizeof(MUSIC_DIR) + NAME_SIZE + 4];
        snprintf(path, sizeof(path), "%s/%s", MUSIC_DIR, name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
        {
            continue;
        }

        strcpy(globalContext.sound_names[count++], name);
    }
    closedir(dir);
    qsort(globalContext.sound_names, count, sizeof(globalContext.sound_names[0]), name_compare);
    return count;
}

// 十字キーで移動、Aで確定、Bで再スキャン、HOME/STARTで終了。
static int choose_song(char *path, size_t path_size)
{
    int count = scan_sounds();
    int selection = 0;
    int redraw = 1;

    while (1)
    {
        if (redraw)
        {
            clear_console();
            printf("GBA PCM Player \n");
            printf("Folder: %s/\n", MUSIC_DIR);
            printf("UP/DOWN: select   A: play   B: rescan\n");
            printf("HOME / GC port 1 START: exit\n\n");

            if (count < 0)
            {
                printf("Folder not found. Create sd:/sounds/\n");
                printf("Press B to rescan.\n");
            }
            else if (count == 0)
            {
                printf("No non-empty .pcm files found.\n");
                printf("Press B to rescan.\n");
            }
            else
            {
                // 選択位置から表示ページ（1ページ12件）を決める。
                int first = (selection / PAGE_SIZE) * PAGE_SIZE;
                int last = first + PAGE_SIZE;
                if (last > count)
                {
                    last = count;
                }
                printf("%d PCM file(s) (showing %d-%d)\n\n", count, first + 1, last);
                for (int i = first; i < last; ++i)
                {
                    // コンソールの幅に収まるようファイル名の表示文字数を制限する。
                    printf("%c %3d  %.42s\n", (i == selection ? '>' : ' '), i + 1, globalContext.sound_names[i]);
                }
            }
            redraw = 0;
        }

        WPAD_ScanPads();
        PAD_ScanPads();

        // 今回新たに押されたキーを取得
        uint32_t new_wii_input = WPAD_ButtonsDown(0);
        uint32_t new_gc_input = PAD_ButtonsDown(0);

        if ((new_wii_input & WPAD_BUTTON_HOME) || (new_gc_input & PAD_BUTTON_START))
        {
            // 終了
            return 0;
        }

        // SDフォルダを更新
        if ((new_wii_input & WPAD_BUTTON_B) || (new_gc_input & PAD_BUTTON_B))
        {
            count = scan_sounds();
            selection = 0;
            redraw = 1;
        }
        else if (count > 0)
        {
            if ((new_wii_input & WPAD_BUTTON_UP) || (new_gc_input & PAD_BUTTON_UP))
            {
                // UP
                selection = (selection + count - 1) % count;
                redraw = 1;
            }
            if ((new_wii_input & WPAD_BUTTON_DOWN) || (new_gc_input & PAD_BUTTON_DOWN))
            {
                // DOWN
                selection = (selection + 1) % count;
                redraw = 1;
            }

            // ファイル選択
            if ((new_wii_input & WPAD_BUTTON_A) || (new_gc_input & PAD_BUTTON_A))
            {
                int n = snprintf(path, path_size, "%s/%s", MUSIC_DIR, globalContext.sound_names[selection]);
                if (n > 0 && (size_t)n < path_size)
                {
                    return 1;
                }
            }
        }
        VIDEO_WaitVSync();
    }
}

// Wiiアプリのエントリポイント
// 表示・コントローラ・SI・SDを初期化して、曲選択と再生を繰り返す。
int main(void)
{
    VIDEO_Init();
    GXRModeObj *mode = VIDEO_GetPreferredMode(NULL);
    void *fb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
    VIDEO_Configure(mode);
    VIDEO_SetNextFramebuffer(fb);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    CON_InitEx(mode, 24, 32, mode->fbWidth - 32, mode->xfbHeight - 48);
    WPAD_Init();
    PAD_Init();
    SI_DisablePolling(SI_CHAN1_BIT);
    printf("Created by saikoro\n");

    // FATファイルシステムを初期化し、SDカードにアクセスできるか確認する。
    if (!fatInitDefault())
    {
        clear_console();
        printf("ERROR: SD mount failed\n");
        printf("HOME / GC port 1 START: exit\n");
        while (1)
        {
            WPAD_ScanPads();
            PAD_ScanPads();
            if ((WPAD_ButtonsDown(0) & WPAD_BUTTON_HOME) || (PAD_ButtonsDown(0) & PAD_BUTTON_START))
            {
                // 待機
                break;
            }
            VIDEO_WaitVSync();
        }
    }
    else
    {
        mkdir(MUSIC_DIR, 0777);
        while (1)
        {
            char path[sizeof(MUSIC_DIR) + NAME_SIZE + 4];

            // 先に曲を選ばせ、確定したパスをplay_song()に渡す。
            if (choose_song(path, sizeof(path)) == 0)
            {
                break;
            }

            // 正常終了
            const PlaySongResult songResult = play_song(path);
            if (songResult == PLAY_SONG_EXIT_APP)
            {
                break;
            }
            // SIタイムアウト（終了）
            if (songResult == PLAY_SONG_SI_TIMEOUT)
            {
                printf("SI timed out. Restart app before next transfer.\n");
                break;
            }

            // 通常エラー時の処理
            if (songResult == PLAY_SONG_FAILED)
            {
                printf("\nA / GC A: menu  |  HOME / START: exit\n");
                while (1)
                {
                    WPAD_ScanPads();
                    PAD_ScanPads();
                    if ((WPAD_ButtonsDown(0) & WPAD_BUTTON_HOME) || (PAD_ButtonsDown(0) & PAD_BUTTON_START))
                    {
                        // 終了
                        exit_app();
                    }
                    if ((WPAD_ButtonsDown(0) & WPAD_BUTTON_A) || (PAD_ButtonsDown(0) & PAD_BUTTON_A))
                    {
                        // 選曲にもどる
                        break;
                    }
                    VIDEO_WaitVSync();
                }
            }
        }
    }

    exit_app();
    return 0;
}

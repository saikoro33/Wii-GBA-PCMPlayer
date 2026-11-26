#include <gba.h>
#include <gba_console.h>
#include <stdint.h>
#include <stdio.h>

#define R16(a) (*(volatile uint16_t *)(a))
#define R32(a) (*(volatile uint32_t *)(a))
#define CODE_BE(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define CODE_LE(a, b, c, d) CODE_BE(d, c, b, a)

// MMIO
#define RCNT R16(0x04000134)
#define JOYCNT R16(0x04000140)
#define JOY_RECV R32(0x04000150)
#define JOY_TRANS R32(0x04000154)
#define BACKDROP R16(0x05000000)
#define SND_H R16(0x04000082)
#define SND_X R16(0x04000084)
#define FIFO_A R32(0x040000A0)
#define DMA1_SRC R32(0x040000BC)
#define DMA1_DST R32(0x040000C0)
#define DMA1_LEN R16(0x040000C4)
#define DMA1_CTRL R16(0x040000C6)
#define TM0_DATA R16(0x04000100)
#define TM0_CTRL R16(0x04000102)

// JoyBus
#define JOY_RESET_FLAG (1u << 0)
#define JOY_RECV_FLAG (1u << 1)
#define JOY_SEND_FLAG (1u << 2)

// PCM
#define PCM_BUFFER_SIZE 8192u
#define PCM_WORD_SIZE 4u
#define PCM_WORD_COUNT (PCM_BUFFER_SIZE / PCM_WORD_SIZE)
#define PCM_DMA_BURST_WORDS 4u
#define PCM_DMA_BURST_COUNT (PCM_WORD_COUNT / PCM_DMA_BURST_WORDS)
#define DMA_FIFO_IRQ ((DMA_ENABLE | DMA_IRQ | DMA_SPECIAL | DMA32 | DMA_REPEAT | DMA_DST_FIXED) >> 16)

#define PCM_SAMPLE_RATE 8192u
#define GBA_CLOCK_HZ 16777216u
#define PCM_TIMER_RELOAD (0x10000u - GBA_CLOCK_HZ / PCM_SAMPLE_RATE)

// Command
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

// Hash
#define FNV_OFFSET_BASIS 2166136261u
#define FNV_PRIME 16777619u

// RGB555
#define COLOR_BLACK RGB5(0, 0, 0)
#define COLOR_WHITE RGB5(31, 31, 31)
#define COLOR_RED RGB5(31, 0, 0)
#define COLOR_GREEN RGB5(0, 31, 0)
#define COLOR_BLUE RGB5(0, 0, 31)
#define COLOR_CYAN RGB5(0, 31, 31)
#define COLOR_MAGENTA RGB5(31, 0, 31)
#define COLOR_YELLOW RGB5(31, 31, 0)

// Soundステータス
enum
{
    MODE_IDLE,
    MODE_PLAYING,
    MODE_STOPPED,
    MODE_FAILED
};

// バッファステータス
enum
{
    BUF_EMPTY,
    BUF_FILLING,
    BUF_HASHED,
    BUF_READY,
    BUF_PLAYING
};

static volatile uint32_t pcm[2][PCM_WORD_COUNT] EWRAM_BSS;
static volatile unsigned char buf_state[2];
static uint32_t hashes[2];
static volatile unsigned mode;
static volatile unsigned active_bank;
static volatile unsigned bank_bursts, bank_limit;
static int rx_bank;
static unsigned rx_count;

static uint32_t hash_bank(unsigned b)
{
    uint32_t h = FNV_OFFSET_BASIS;
    for (unsigned i = 0; i < PCM_WORD_COUNT; ++i)
    {
        h = (h ^ pcm[b][i]) * FNV_PRIME;
    }
    return h;
}

static void dma_from(const volatile uint32_t *src)
{
    DMA1_CTRL = 0;
    DMA1_SRC = (uint32_t)(uintptr_t)src;
    DMA1_DST = (uint32_t)(uintptr_t)&DSOUND_FIFOA;
    DMA1_LEN = PCM_DMA_BURST_WORDS;
    DMA1_CTRL = DMA_FIFO_IRQ;
}

static void stop_sound(void)
{
    TM0_CTRL = 0;
    DMA1_CTRL = 0;
    SND_H = SNDA_RESET_FIFO;
}

static void fail_audio(void)
{
    stop_sound();
    mode = MODE_FAILED;
    JOY_TRANS = UNDERRUN;
    BACKDROP = COLOR_RED;
}

static void dma1_irq(void)
{
    if (mode != MODE_PLAYING)
    {
        return;
    }
    if (++bank_bursts != bank_limit)
    {
        return;
    }

    unsigned next = active_bank ^ 1u;
    if (buf_state[next] != BUF_READY)
    {
        fail_audio();
        return;
    }

    dma_from(pcm[next]);

    buf_state[active_bank] = BUF_EMPTY;
    buf_state[next] = BUF_PLAYING;

    JOY_TRANS = (active_bank ? FREE_B : FREE_A);

    active_bank = next;
    bank_bursts = 0;
    bank_limit = PCM_DMA_BURST_COUNT;

    BACKDROP = (next ? COLOR_CYAN : COLOR_MAGENTA);
}

// 再生開始
static void start_sound(void)
{
    stop_sound();

    SND_X = SNDSTAT_ENABLE;
    SND_H = (SNDA_VOL_100 | SNDA_R_ENABLE | SNDA_L_ENABLE | SNDA_RESET_FIFO);

    active_bank = 0;
    bank_bursts = 0;
    bank_limit = (PCM_DMA_BURST_COUNT - 1u);
    buf_state[0] = BUF_PLAYING;

    // 開始時の初期4Byteは埋めておく
    for (unsigned i = 0; i < PCM_DMA_BURST_WORDS; ++i)
    {
        FIFO_A = pcm[0][i];
    }

    dma_from(&pcm[0][PCM_DMA_BURST_WORDS]);
    TM0_DATA = PCM_TIMER_RELOAD;
    TM0_CTRL = TIMER_START;
}

static void show_title(void)
{
    consoleDemoInit();
    BACKDROP = COLOR_BLUE;
    BG_COLORS[241] = COLOR_WHITE;
    iprintf("\x1b[10;8HCreated By \"saikoro\"");
}

static void reset_session(void)
{
    stop_sound();
    mode = MODE_IDLE;
    buf_state[0] = BUF_EMPTY;
    buf_state[1] = BUF_EMPTY;
    rx_bank = -1;
    rx_count = 0;
    JOY_TRANS = 0;
    BACKDROP = COLOR_BLUE;
}

int main(void)
{
    show_title();
    irqInit();
    irqSet(IRQ_DMA1, dma1_irq); //IRQセット
    irqEnable(IRQ_DMA1);

    JOY_TRANS = 0;
    JOYCNT = (JOY_RESET_FLAG | JOY_RECV_FLAG | JOY_SEND_FLAG);
    RCNT = R_JOYBUS;

    reset_session();
    while (1)
    {
        uint16_t flags = JOYCNT;

        // JoyBusリセット発生
        if (flags & JOY_RESET_FLAG)
        {
            JOYCNT = JOY_RESET_FLAG;
            reset_session();
        }

        // 
        if (flags & JOY_SEND_FLAG)
        {
            JOYCNT = JOY_SEND_FLAG;
        }

        // 受け取り失敗
        if (!(flags & JOY_RECV_FLAG))
        {
            continue;
        }

        uint32_t recieve_data = JOY_RECV; //受信データ
        JOYCNT = JOY_RECV_FLAG;
        if (mode == MODE_FAILED)
        {
            if (recieve_data == STOP)
            {
                stop_sound();
                rx_bank = -1;
                mode = MODE_STOPPED;

                JOY_TRANS = STOP;
                BACKDROP = COLOR_GREEN;
            }
            else
            {
                // バッファ転送とかが間に合わないなど
                JOY_TRANS = UNDERRUN;
            }
            continue;
        }

        // バンク有効時
        if (rx_bank >= 0)
        {
            unsigned b = (unsigned)rx_bank;
            pcm[b][rx_count++] = recieve_data;
            if (rx_count == PCM_WORD_COUNT)
            {
                hashes[b] = hash_bank(b);
                buf_state[b] = BUF_HASHED;
                rx_bank = -1;
                JOY_TRANS = (b ? READY_B : READY_A);
                BACKDROP = COLOR_CYAN;
            }
            else
            {
                JOY_TRANS = 0xA0000000u | rx_count;
            }
            continue;
        }

        if (recieve_data == START_A || recieve_data == START_B)
        {
            unsigned b = (recieve_data == START_B);
            if (buf_state[b] != BUF_EMPTY || mode == MODE_FAILED || mode == MODE_STOPPED)
            {
                JOY_TRANS = BAD_CMD;
            }
            else
            {
                buf_state[b] = BUF_FILLING;
                rx_bank = (int)b;
                rx_count = 0;
                JOY_TRANS = recieve_data;
            }
        }
        else if (recieve_data == HASH_A || recieve_data == HASH_B)
        {
            unsigned b = (recieve_data == HASH_B);
            JOY_TRANS = buf_state[b] == BUF_HASHED ? hashes[b] : BAD_CMD;
        }
        else if (recieve_data == COMMIT_A || recieve_data == COMMIT_B)
        {
            unsigned b = (recieve_data == COMMIT_B);
            if (buf_state[b] == BUF_HASHED)
            {
                buf_state[b] = BUF_READY;
                JOY_TRANS = recieve_data;
            }
            else
            {
                JOY_TRANS = BAD_CMD;
            }
        }
        else if (recieve_data == PLAY && mode == MODE_IDLE && buf_state[0] == BUF_READY && buf_state[1] == BUF_READY)
        {
            mode = MODE_PLAYING;
            JOY_TRANS = PLAY;
            start_sound();
        }
        else if (recieve_data == STOP)
        {
            stop_sound();
            mode = MODE_STOPPED;
            JOY_TRANS = STOP;
            BACKDROP = COLOR_GREEN;
        }
        else
        {
            JOY_TRANS = BAD_CMD;
        }
    }
}
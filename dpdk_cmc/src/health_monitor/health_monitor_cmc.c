#include "health_monitor.h"

#include <stdio.h>
#include <string.h>
#include <inttypes.h>

// ============================================================================
// ANSI Renk ve Format Kodları (Terminal Okunabilirliği İçin)
// ============================================================================
#define C_RESET  "\x1b[0m"
#define C_CYAN   "\x1b[36m"
#define C_BOLD   "\x1b[1m"
#define C_YELLOW "\x1b[33m"
#define C_DIM    "\x1b[2m"
#define C_RED    "\x1b[31m"
#define C_GREEN  "\x1b[32m"

// Toplam tablo genişliği (Çerçeveler hariç iç alan)
#define HM_TABLE_WIDTH 112

// ============================================================================
// VL-ID → kullanıcı dostu etiket
// ============================================================================
static const char *hm_vl_label(uint16_t vl_id)
{
    switch (vl_id) {
        case 2021: return "DPM-1";
        case 2042: return "DPM-2";
        case 2063: return "DPM-3";
        case 2084: return "DPM-4";
        case 2105: return "DPM-5";
        case 8009: return "DSM-A";
        case 8109: return "DSM-B";
        default:   return "VL?";
    }
}

// ============================================================================
// DPM VL flow counters — DPM VL-ID'sine göre RX/TX base VL-IDX aralığı
// ----------------------------------------------------------------------------
// Her DPM 104 RX + 104 TX akış sayacı gönderir. Akış i için:
//   RX VL-IDX = rx_base + i   (ingress, paketin DPM'e girdiği VL)
//   TX VL-IDX = tx_base + i   (egress, DPM'in bir sonraki DPM'e gönderdiği VL)
// Zincir mantığı: DPM-N'in TX base'i = DPM-(N+1)'in RX base'i.
// true → bilinen DPM; false → base bilinmiyor (ham index gösterilir).
// ============================================================================
static bool dpm_vl_bases(uint16_t vl_id, uint16_t *rx_base, uint16_t *tx_base)
{
    switch (vl_id) {
        case 2021: *rx_base = 10001; *tx_base = 10105; return true; // DPM-1
        case 2042: *rx_base = 10105; *tx_base = 10209; return true; // DPM-2
        case 2063: *rx_base = 10209; *tx_base = 10313; return true; // DPM-3
        case 2084: *rx_base = 10313; *tx_base = 10417; return true; // DPM-4
        case 2105: *rx_base = 10417; *tx_base = 10521; return true; // DPM-5
        default:   *rx_base = 0;     *tx_base = 0;     return false;
    }
}

// ============================================================================
// Decode yardımcıları (her biri kendi static buffer'ında string döner;
// aynı printf'te 2 kez kullanılabilir diye 2-slot ring)
// ============================================================================
static const char *fmt_ver(uint64_t v)
{
    static char rings[2][16];
    static int idx = 0;
    char *buf = rings[idx];
    idx = (idx + 1) & 1;
    unsigned a = (unsigned)((v >> 16) & 0xFF);
    unsigned b = (unsigned)((v >>  8) & 0xFF);
    unsigned c = (unsigned)( v        & 0xFF);
    snprintf(buf, 16, "%u.%u.%u", a, b, c);
    return buf;
}

// 1/100 °C birimi, signed. Negatif sıcaklıkları doğru yorumlamak için
// çağıran taraf uint→signed cast'i (gerekirse sign-extend ile) yapmalı.
static const char *fmt_temp(int32_t v)
{
    static char buf[16];
    int abs_v = (v < 0) ? -v : v;
    snprintf(buf, sizeof(buf), "%s%d.%02d C",
             (v < 0 ? "-" : ""), abs_v / 100, abs_v % 100);
    return buf;
}

// SFP / SFF-8472: signed 16-bit ham değer, 1/256 °C birimi.
// Field uint64'e gömülmüş; düşük 16 bit'i int16 olarak yorumla.
static const char *fmt_xcvr_temp(uint64_t v)
{
    static char buf[24];
    int16_t raw = (int16_t)(v & 0xFFFF);
    int abs_raw = (raw < 0) ? -raw : raw;
    int whole   = abs_raw / 256;
    int frac    = (abs_raw % 256) * 100 / 256;   // 2 ondalık, truncation
    snprintf(buf, sizeof(buf), "%s%d.%02d C", (raw < 0 ? "-" : ""), whole, frac);
    return buf;
}

static const char *fmt_vcc(uint32_t v)
{
    static char buf[16];
    snprintf(buf, sizeof(buf), "%u.%04u V", v / 10000u, v % 10000u);
    return buf;
}

static const char *port_speed_str(uint64_t v)
{
    switch (v) {
        case 0: return "10M";
        case 1: return "100M";
        case 2: return "1G";
        default: return "?";
    }
}

static const char *ptp_dev_str(uint8_t v)
{
    switch (v) {
        case 0: return "slave";
        case 1: return "master";
        case 3: return "GM";
        default: return "?";
    }
}

static void banner(uint16_t vl_id, const char *title, unsigned packets)
{
    char buffer[128];
    if (packets > 1) {
        snprintf(buffer, sizeof(buffer), "[%s] %s  " C_YELLOW "(×%u packets)" C_CYAN, hm_vl_label(vl_id), title, packets);
    } else {
        snprintf(buffer, sizeof(buffer), "[%s] %s", hm_vl_label(vl_id), title);
    }

    printf("\n" C_CYAN C_BOLD);
    printf("╔════════════════════════════════════════════════════════════════════════════════════════════════════════════════╗\n");
    
    if (packets > 1) {
        char raw_buf[128];
        snprintf(raw_buf, sizeof(raw_buf), "[%s] %s  (×%u packets)", hm_vl_label(vl_id), title, packets);
        int pad = HM_TABLE_WIDTH - strlen(raw_buf);
        printf("║ %s%*s ║\n", buffer, (pad > 0 ? pad : 0), "");
    } else {
        int pad = HM_TABLE_WIDTH - (strlen(hm_vl_label(vl_id)) + strlen(title) + 3);
        printf("║ %s%*s ║\n", buffer, (pad > 0 ? pad : 0), "");
    }
    
    printf("╠════════════════════════════════════════════════════════════════════════════════════════════════════════════════╣\n");
    printf(C_RESET);
}

static void hr(void)
{
    printf(C_DIM);
    printf("╟────────────────────────────────────────────────────────────────────────────────────────────────────────────────╢\n");
    printf(C_RESET);
}

static void table_footer(void)
{
    printf(C_CYAN C_BOLD);
    printf("╚════════════════════════════════════════════════════════════════════════════════════════════════════════════════╝\n");
    printf(C_RESET "\n");
}

// VL-ID etiketi olmayan, serbest başlıklı banner (cross-DPM özet tabloları için).
static void banner_plain(const char *title)
{
    printf("\n" C_CYAN C_BOLD);
    printf("╔════════════════════════════════════════════════════════════════════════════════════════════════════════════════╗\n");
    int pad = HM_TABLE_WIDTH - (int)strlen(title);
    printf("║ %s%*s ║\n", title, (pad > 0 ? pad : 0), "");
    printf("╠════════════════════════════════════════════════════════════════════════════════════════════════════════════════╣\n");
    printf(C_RESET);
}

// ============================================================================
// Pcs_profile_stats
// ============================================================================
void print_pcs_profile_stats(const Pcs_profile_stats *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    
    banner(vl_id, "PCS PROFILE STATS", packets);

    // 2 + 20 + 3 + 87 = 112
    printf("║  %-20s : %-87" PRIu64 " ║\n", "Sample Count", d->sample_count);
    printf("║  %-20s : %-84" PRIu64 " ns ║\n", "Latest Read Time", d->latest_read_time);
    printf("║  %-20s : %-84" PRIu64 " ns ║\n", "Total Run Time", d->total_run_time);

    hr();
    // 2 + 16 + 3 + 20 + 3 + 68 = 112
    printf("║  " C_BOLD "%-16s" C_RESET " │ " C_BOLD "%-20s" C_RESET " │ " C_BOLD "%-68s" C_RESET " ║\n", 
           "CPU EXEC TIME", "Percentage (%)", "Usage (ns)");
    printf("║  %-16s │ %-20u │ %-68" PRIu64 " ║\n", "Minimum", 
           d->cpu_exec_time.min_exec_time.percentage, d->cpu_exec_time.min_exec_time.usage);
    printf("║  %-16s │ %-20u │ %-68" PRIu64 " ║\n", "Maximum", 
           d->cpu_exec_time.max_exec_time.percentage, d->cpu_exec_time.max_exec_time.usage);
    printf("║  %-16s │ %-20u │ %-68" PRIu64 " ║\n", "Average", 
           d->cpu_exec_time.avg_exec_time.percentage, d->cpu_exec_time.avg_exec_time.usage);
    printf("║  %-16s │ %-20u │ %-68" PRIu64 " ║\n", "Latest", 
           d->cpu_exec_time.last_exec_time.percentage, d->cpu_exec_time.last_exec_time.usage);

    hr();
    // 2 + 16 + 3 + 20 + 3 + 20 + 3 + 45 = 112
    printf("║  " C_BOLD "%-16s" C_RESET " │ " C_BOLD "%-20s" C_RESET " │ " C_BOLD "%-20s" C_RESET " │ " C_BOLD "%-45s" C_RESET " ║\n", 
           "MEMORY PROFILE", "Total (B)", "Used (B)", "Max Used (B)");
    printf("║  %-16s │ %-20zu │ %-20zu │ %-45zu ║\n", "Heap", 
           d->heap_mem.total_size, d->heap_mem.used_size, d->heap_mem.max_used_size);
    printf("║  %-16s │ %-20zu │ %-20zu │ %-45zu ║\n", "Stack", 
           d->stack_mem.total_size, d->stack_mem.used_size, d->stack_mem.max_used_size);

    table_footer();
}

// ============================================================================
// COUNTERS_DPM / COUNTERS_DSM
// ============================================================================
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
static void print_counters_body(const uint64_t *send, const uint64_t *send_fail,
                                const uint64_t *receive, const uint64_t *crc_pass,
                                const uint64_t *crc_fail, const uint64_t *drop,
                                unsigned rows, const char *row_label)
{
    printf("║  " C_BOLD "%-4s" C_RESET " │ " C_BOLD "%-15s" C_RESET " │ " C_BOLD "%-12s" C_RESET " │ " 
           C_BOLD "%-15s" C_RESET " │ " C_BOLD "%-15s" C_RESET " │ " C_BOLD "%-12s" C_RESET " │ " 
           C_BOLD "%-19s" C_RESET " ║\n",
           row_label, "Send", "Send Fail", "Receive", "CRC Pass", "CRC Fail", "Pkg Drop");
    hr();

    unsigned shown = 0;
    for (unsigned i = 0; i < rows; i++) {
        uint64_t s = send[i], sf = send_fail[i], r = receive[i];
        uint64_t cp = crc_pass[i], cf = crc_fail[i], pd = drop[i];
        
        if ((s | sf | r | cp | cf | pd) == 0) continue;
        
        printf("║  %-4u │ %-15" PRIu64 " │ %-12" PRIu64 " │ %-15" PRIu64 
               " │ %-15" PRIu64 " │ %-12" PRIu64 " │ %-19" PRIu64 " ║\n",
               i, s, sf, r, cp, cf, pd);
        shown++;
    }
    
    if (shown == 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "(Tüm %u bağlantı noktası için sayaçlar sıfır)", rows);
        printf("║  " C_DIM "%-110s" C_RESET " ║\n", msg);
    }

    table_footer();
}

void print_counters_dpm(const COUNTERS_DPM *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    banner(vl_id, "INTER-LRM COUNTERS DPM", packets);
    print_counters_body(d->send_count, d->send_fail_count, d->receive_count,
                        d->crc_pass_count, d->crc_fail_count, d->pkg_drop_count,
                        SRC_MAX_CONN, "SRC");
}

void print_counters_inter_dpm(const COUNTERS_INTER_DPM *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    banner(vl_id, "INTRA-LRM COUNTERS DPM", packets);
    print_counters_body(d->send_count, d->send_fail_count, d->receive_count,
                        d->crc_pass_count, d->crc_fail_count, d->pkg_drop_count,
                        SRC_DPM_MAX_CONN, "SRC");
}

void print_counters_dsm(const COUNTERS_DSM *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    banner(vl_id, "INTER-LRM COUNTERS DSM", packets);
    print_counters_body(d->send_count, d->send_fail_count, d->receive_count,
                        d->crc_pass_count, d->crc_fail_count, d->pkg_drop_count,
                        DST_MAX_CONN, "DST");
}
#pragma GCC diagnostic pop

// ============================================================================
// DPM VL kümülatif sayaç biriktirici (accumulator)
// ----------------------------------------------------------------------------
// ÖNEMLİ: Gelen paket KÜMÜLATİF DEĞİL — her paket o ~1 sn'lik pencerede
// yapılan TX/RX'i (delta) taşır. Toplam TX/RX'i ve kümülatif kaybı
// görebilmek için bu saniyelik değerleri kendi tarafımızda biriktiriyoruz.
// Biriktirme dashboard thread'inde (tek tüketici) yapılır → kilit gerekmez.
// Bir tick'te aynı DPM'den 2+ paket gelirse hepsi toplanmalı; bu yüzden
// hm_print_dashboard drained item'ların TAMAMI üzerinde (dedup'tan önce)
// dpm_vl_accumulate() çağırır.
// ============================================================================
typedef struct {
    uint64_t rx_total[DPM_VL_PORT_COUNT];   // kümülatif RX (akış i = base+i)
    uint64_t tx_total[DPM_VL_PORT_COUNT];   // kümülatif TX
    bool     valid;                         // en az bir paket biriktirildi mi
} dpm_vl_accum_t;

static dpm_vl_accum_t g_dpm_accum[5];       // index 0..4 → DPM-1..5

static int dpm_index(uint16_t vl_id)
{
    switch (vl_id) {
        case 2021: return 0;
        case 2042: return 1;
        case 2063: return 2;
        case 2084: return 3;
        case 2105: return 4;
        default:   return -1;
    }
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
// Bir paketin saniyelik TX/RX değerlerini ilgili DPM'in kümülatif toplamına ekler.
void dpm_vl_accumulate(uint16_t vl_id, const COUNTERS_DPM_VL *d)
{
    int idx = dpm_index(vl_id);
    if (idx < 0 || d == NULL) return;
    for (unsigned i = 0; i < (unsigned)DPM_VL_PORT_COUNT; i++) {
        g_dpm_accum[idx].rx_total[i] += d->rx_count[i];
        g_dpm_accum[idx].tx_total[i] += d->tx_count[i];
    }
    g_dpm_accum[idx].valid = true;
}
#pragma GCC diagnostic pop

// ============================================================================
// COUNTERS_DPM_VL — per-VL RX/TX akış sayaçları (kümülatif gösterim)
// ----------------------------------------------------------------------------
// 104 RX + 104 TX akış; tablo 2'li sütun (52 fiziksel satır) halinde basılır,
// böylece tüm 104 akış tek tabloda görünür. Sol sütun akış 0..51, sağ sütun
// akış 52..103. Her hücre: RX VL-IDX, RX count, TX VL-IDX, TX count.
// ============================================================================
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
void print_counters_dpm_vl(const COUNTERS_DPM_VL *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    banner(vl_id, "DPM VL FLOW COUNTERS (RX/TX, kumulatif)", packets);

    uint16_t rx_base = 0, tx_base = 0;
    bool known = dpm_vl_bases(vl_id, &rx_base, &tx_base);
    int  idx   = dpm_index(vl_id);

    // Gösterilecek değerler KÜMÜLATİF toplamdır (paket saniyelik gelir,
    // biriktirici tutar). Bilinmeyen VL için biriktirici slotu yoksa son
    // paketin ham saniyelik değerleri gösterilir.
    uint64_t rx[DPM_VL_PORT_COUNT], tx[DPM_VL_PORT_COUNT];
    if (idx >= 0) {
        for (unsigned i = 0; i < (unsigned)DPM_VL_PORT_COUNT; i++) {
            rx[i] = g_dpm_accum[idx].rx_total[i];
            tx[i] = g_dpm_accum[idx].tx_total[i];
        }
    } else {
        for (unsigned i = 0; i < (unsigned)DPM_VL_PORT_COUNT; i++) {
            rx[i] = d->rx_count[i];
            tx[i] = d->tx_count[i];
        }
    }

    char info[128];
    if (known) {
        snprintf(info, sizeof(info),
                 "RX VL %u..%u (ingress)  TX VL %u..%u (egress)  -  kumulatif toplam (boot'tan beri)",
                 rx_base, (unsigned)(rx_base + DPM_VL_PORT_COUNT - 1),
                 tx_base, (unsigned)(tx_base + DPM_VL_PORT_COUNT - 1));
    } else {
        snprintf(info, sizeof(info),
                 "VL base araligi bilinmiyor - ham saniyelik deger, ham akis index'i (0..%u)",
                 (unsigned)(DPM_VL_PORT_COUNT - 1));
    }
    printf("║  " C_DIM "%-107s" C_RESET " ║\n", info);
    hr();

    // İki yarım sütunlu başlık (her yarı: RXvl, RX count, TXvl, TX count)
    printf("║  " C_BOLD "%-6s %-19s %-6s %-19s" C_RESET " │ "
           C_BOLD "%-6s %-19s %-6s %-19s" C_RESET " ║\n",
           "RXvl", "RX total", "TXvl", "TX total",
           "RXvl", "RX total", "TXvl", "TX total");
    hr();

    const unsigned half = DPM_VL_PORT_COUNT / 2; // 52
    for (unsigned r = 0; r < half; r++) {
        unsigned li = r;          // sol sütundaki akış
        unsigned ri = r + half;   // sağ sütundaki akış
        printf("║  %-6u %-19" PRIu64 " %-6u %-19" PRIu64 " │ %-6u %-19" PRIu64 " %-6u %-19" PRIu64 " ║\n",
               (unsigned)(rx_base + li), rx[li], (unsigned)(tx_base + li), tx[li],
               (unsigned)(rx_base + ri), rx[ri], (unsigned)(tx_base + ri), tx[ri]);
    }

    table_footer();
}
#pragma GCC diagnostic pop

// ============================================================================
// Inter-DPM VL paket kaybı (cross-DPM)
// ----------------------------------------------------------------------------
// Komşu DPM'ler zincir halinde: DPM-N'in TX VL aralığı = DPM-(N+1)'in RX VL
// aralığı ve index hizalı (DPM-N.tx ↔ DPM-(N+1).rx, aynı VL-IDX).
// Kümülatif kayıp = sender.tx_total[i] - receiver.rx_total[i] (biriktirilmiş
// toplamlar üzerinden); yalnızca loss>0 (gerçek kayıp) satırları gösterilir.
//   Eşleşmeyen uçlar (loss tablosuna girmez):
//     DPM-1.RX (10001-10104) — gönderen yok
//     DPM-5.TX (10521-10624) — alıcı yok
// ============================================================================
void print_dpm_vl_loss_table(void)
{
    // Hiç DPM VL paketi biriktirilmediyse tabloyu basma.
    bool any_valid = false;
    for (int k = 0; k < 5; k++) any_valid |= g_dpm_accum[k].valid;
    if (!any_valid) return;

    static const struct {
        uint16_t    sender_vl;   // TX tarafı (DPM-N)
        uint16_t    recv_vl;     // RX tarafı (DPM-N+1)
        const char *label;
    } links[4] = {
        {2021, 2042, "DPM-1->DPM-2"},
        {2042, 2063, "DPM-2->DPM-3"},
        {2063, 2084, "DPM-3->DPM-4"},
        {2084, 2105, "DPM-4->DPM-5"},
    };

    banner_plain("INTER-DPM VL PACKET LOSS  (loss = TX_sender - RX_receiver, sadece loss>0)");

    printf("║  " C_BOLD "%-16s │ %-10s │ %-24s │ %-24s │ %-22s" C_RESET " ║\n",
           "Link", "VL-IDX", "TX (sender)", "RX (receiver)", "Loss");
    hr();

    uint64_t grand_loss = 0;
    unsigned lossy_rows = 0;

    for (int L = 0; L < 4; L++) {
        int si = dpm_index(links[L].sender_vl);
        int ri = dpm_index(links[L].recv_vl);
        if (si < 0 || ri < 0) continue;

        if (!g_dpm_accum[si].valid || !g_dpm_accum[ri].valid) {
            char note[128];
            snprintf(note, sizeof(note), "%s : veri bekleniyor (paket gelmedi)", links[L].label);
            printf("║  " C_DIM "%-107s" C_RESET " ║\n", note);
            continue;
        }

        // Link'in paylaşılan VL-IDX base'i = sender'ın TX base'i.
        uint16_t rx_base = 0, tx_base = 0;
        dpm_vl_bases(links[L].sender_vl, &rx_base, &tx_base);

        for (unsigned i = 0; i < (unsigned)DPM_VL_PORT_COUNT; i++) {
            uint64_t tx = g_dpm_accum[si].tx_total[i];   // kümülatif gönderilen
            uint64_t rx = g_dpm_accum[ri].rx_total[i];   // kümülatif alınan
            if (tx <= rx) continue;                       // sadece loss>0
            uint64_t loss = tx - rx;
            grand_loss += loss;
            lossy_rows++;
            printf("║  %-16s │ %-10u │ %-24" PRIu64 " │ %-24" PRIu64 " │ " C_RED "%-22" PRIu64 C_RESET " ║\n",
                   links[L].label, (unsigned)(tx_base + i), tx, rx, loss);
        }
    }

    if (lossy_rows == 0) {
        printf("║  " C_GREEN "%-107s" C_RESET " ║\n",
               "Tum linkler dengeli — paket kaybi yok.");
    } else {
        char sum[128];
        snprintf(sum, sizeof(sum), "TOPLAM: %u VL'de kayip, toplam %" PRIu64 " paket kayboldu.",
                 lossy_rows, grand_loss);
        printf("║  " C_BOLD C_RED "%-107s" C_RESET " ║\n", sum);
    }

    table_footer();
}

// ============================================================================
// tA664ESMonitoring
// ============================================================================
void print_dtn_es_monitoring(const tA664ESMonitoring *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    banner(vl_id, "DTN ES MONITORING", packets);

    // Karmaşık formatlamalar (string birleştirmeler) için ve 107 limitini 
    // korumak için kullanacağımız geçici tampon:
    char buf[128];

    // ========================================================================
    // [ IDENTITY ]
    // ========================================================================
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ IDENTITY ]");
    
    snprintf(buf, sizeof(buf), "%s   (raw=%" PRIu64 ")", fmt_ver(d->A664_ES_FW_VER), d->A664_ES_FW_VER);
    printf("║  %-30s : %-74s ║\n", "FW_VER", buf);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "DEV_ID", d->A664_ES_DEV_ID);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "MODE", d->A664_ES_MODE);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "CONFIG_ID", d->A664_ES_CONFIG_ID);
    
    snprintf(buf, sizeof(buf), "%" PRIu64 "   (%s)", d->A664_ES_BIT_STATUS, d->A664_ES_BIT_STATUS == 1 ? "PASS" : "FAIL");
    printf("║  %-30s : %-74s ║\n", "BIT_STATUS", buf);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "CONFIG_STATUS", d->A664_ES_CONFIG_STATUS);
    
    snprintf(buf, sizeof(buf), "0x%02X   (ES=%c SW=%c SW-ES=%c)",
           d->A664_BSP_CONFIG_STATUS,
           (d->A664_BSP_CONFIG_STATUS & 0x1) ? 'Y' : '-',
           (d->A664_BSP_CONFIG_STATUS & 0x2) ? 'Y' : '-',
           (d->A664_BSP_CONFIG_STATUS & 0x4) ? 'Y' : '-');
    printf("║  %-30s : %-74s ║\n", "BSP_CONFIG_STATUS", buf);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "VENDOR_TYPE", d->A664_ES_VENDOR_TYPE);
    printf("║  %-30s : %-74d ║\n", "SW_ES_ENABLE", (int)d->A664_SW_ES_ENABLE);

    // ========================================================================
    // [ PTP ]
    // ========================================================================
    hr();
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ PTP ]");
    printf("║  %-30s : %-74u ║\n", "CONFIG_ID", d->A664_PTP_CONFIG_ID);
    snprintf(buf, sizeof(buf), "%u   (%s)", d->A664_PTP_DEVICE_TYPE, ptp_dev_str(d->A664_PTP_DEVICE_TYPE));
    printf("║  %-30s : %-74s ║\n", "DEVICE_TYPE", buf);
    printf("║  %-30s : %-74u ║\n", "RC_STATUS", d->A664_PTP_RC_STATUS);
    printf("║  %-30s : %-74u ║\n", "PORT_A_SYNC", d->A664_PTP_PORT_A_SYNC);
    printf("║  %-30s : %-74u ║\n", "PORT_B_SYNC", d->A664_PTP_PORT_B_SYNC);
    printf("║  %-30s : %-74u ║\n", "SYNC_VL_ID", d->A664_PTP_SYNC_VL_ID);
    printf("║  %-30s : %-74u ║\n", "REQ_VL_ID", d->A664_PTP_REQ_VL_ID);
    printf("║  %-30s : %-74u ║\n", "RES_VL_ID", d->A664_PTP_RES_VL_ID);
    printf("║  %-30s : %-74u ║\n", "TOD_NETWORK", d->A664_PTP_TOD_NETWORK);

    // ========================================================================
    // [ HW & LINK ]
    // ========================================================================
    hr();
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ HW & LINK ]");
    snprintf(buf, sizeof(buf), "%s   (raw=%u)",
             fmt_temp((int32_t)d->A664_ES_HW_TEMP), d->A664_ES_HW_TEMP);
    printf("║  %-30s : %-74s ║\n", "HW_TEMP", buf);
    
    snprintf(buf, sizeof(buf), "%s   (raw=%u)", fmt_vcc(d->A664_ES_HW_VCC_INT), d->A664_ES_HW_VCC_INT);
    printf("║  %-30s : %-74s ║\n", "HW_VCC_INT", buf);
    
    snprintf(buf, sizeof(buf), "%" PRIu64 "   (%s)", d->A664_ES_PORT_SPEED, port_speed_str(d->A664_ES_PORT_SPEED));
    printf("║  %-30s : %-74s ║\n", "PORT_SPEED", buf);
    
    snprintf(buf, sizeof(buf), "%" PRIu64 "   (%s)", d->A664_ES_PORT_A_STATUS, d->A664_ES_PORT_A_STATUS ? "UP" : "DOWN");
    printf("║  %-30s : %-74s ║\n", "PORT_A_STATUS", buf);
    
    snprintf(buf, sizeof(buf), "%" PRIu64 "   (%s)", d->A664_ES_PORT_B_STATUS, d->A664_ES_PORT_B_STATUS ? "UP" : "DOWN");
    printf("║  %-30s : %-74s ║\n", "PORT_B_STATUS", buf);

    // ========================================================================
    // [ TX COUNTERS ]
    // ========================================================================
    hr();
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ TX COUNTERS ]");
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_INCOMING", d->A664_ES_TX_INCOMING_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_A_OUTGOING", d->A664_ES_TX_A_OUTGOING_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_B_OUTGOING", d->A664_ES_TX_B_OUTGOING_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_VLID_DROP", d->A664_ES_TX_VLID_DROP_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_LMIN_LMAX_DROP", d->A664_ES_TX_LMIN_LMAX_DROP_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_MAX_JITTER_DROP", d->A664_ES_TX_MAX_JITTER_DROP_COUNT);

    // ========================================================================
    // [ RX COUNTERS ]
    // ========================================================================
    hr();
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ RX COUNTERS ]");
    printf("║  %-30s : %-74" PRIu64 " ║\n", "RX_A_INCOMING", d->A664_ES_RX_A_INCOMING_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "RX_B_INCOMING", d->A664_ES_RX_B_INCOMING_COUNT);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "RX_OUTGOING", d->A664_ES_RX_OUTGOING_COUNT);
    
    // --- Port A Drops (Taşmayı önlemek için 3 sütunlu ızgara yapısı) ---
    // ( 8 + 19 ) + ( 11 + 19 ) + ( 7 + 20 ) = 84 < 107 Güvenli!
    printf("║  " C_YELLOW "%-107s" C_RESET " ║\n", "Port A Drops:");
    printf("║      vlid    : %-19" PRIu64 " lmin/lmax : %-19" PRIu64 " net    : %-20" PRIu64 " ║\n",
           d->A664_ES_RX_A_VLID_DROP_COUNT, d->A664_ES_RX_A_LMIN_LMAX_DROP_COUNT, d->A664_ES_RX_A_NET_ERR_COUNT);
    printf("║      seq     : %-19" PRIu64 " crc       : %-19" PRIu64 " ipchk  : %-20" PRIu64 " ║\n",
           d->A664_ES_RX_A_SEQ_ERR_COUNT, d->A664_ES_RX_A_CRC_ERROR_COUNT, d->A664_ES_RX_A_IP_CHECKSUM_ERROR_COUNT);

    // --- Port B Drops ---
    printf("║  " C_YELLOW "%-107s" C_RESET " ║\n", "Port B Drops:");
    printf("║      vlid    : %-19" PRIu64 " lmin/lmax : %-19" PRIu64 " net    : %-20" PRIu64 " ║\n",
           d->A664_ES_RX_B_VLID_DROP_COUNT, d->A664_ES_RX_B_LMIN_LMAX_DROP_COUNT, d->A664_ES_RX_B_NET_ERR_COUNT);
    printf("║      seq     : %-19" PRIu64 " crc       : %-19" PRIu64 " ipchk  : %-20" PRIu64 " ║\n",
           d->A664_ES_RX_B_SEQ_ERR_COUNT, d->A664_ES_RX_B_CRC_ERROR_COUNT, d->A664_ES_RX_B_IP_CHECKSUM_ERROR_COUNT);

    // ========================================================================
    // [ BSP (Driver) ]
    // ========================================================================
    hr();
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ BSP (DRIVER) ]");
    snprintf(buf, sizeof(buf), "%s   (raw=%" PRIu64 ")", fmt_ver(d->A664_BSP_VER), d->A664_BSP_VER);
    printf("║  %-30s : %-74s ║\n", "VER", buf);
    
    snprintf(buf, sizeof(buf), "pkts=%-15" PRIu64 " bytes=%-15" PRIu64 " errs=%-15" PRIu64, 
             d->A664_BSP_TX_PACKET_COUNT, d->A664_BSP_TX_BYTE_COUNT, d->A664_BSP_TX_ERROR_COUNT);
    printf("║  %-30s : %-74s ║\n", "TX", buf);
    
    snprintf(buf, sizeof(buf), "pkts=%-15" PRIu64 " bytes=%-15" PRIu64 " errs=%-15" PRIu64, 
             d->A664_BSP_RX_PACKET_COUNT, d->A664_BSP_RX_BYTE_COUNT, d->A664_BSP_RX_ERROR_COUNT);
    printf("║  %-30s : %-74s ║\n", "RX (Success)", buf);
    
    printf("║  %-30s : %-74" PRIu64 " ║\n", "RX (Missed Frames)", d->A664_BSP_RX_MISSED_FRAME_COUNT);
    
    // Değişken adı tam 30 karakter. Kalıbımıza %100 oturuyor.
    printf("║  %-30s : %-74" PRIu64 " ║\n", "ES_BSP_QUEUING_RX_VL_PORT_DROP", d->A664_ES_BSP_QUEUING_RX_VL_PORT_DROP_COUNT);

    table_footer();
}

// ============================================================================
// tA664SWMonitoring
// ============================================================================
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
void print_dtn_sw_monitoring(const tA664SWMonitoring *d, uint16_t vl_id, unsigned packets)
{
    if (d == NULL) return;
    banner(vl_id, "DTN SW MONITORING", packets);

    const a664SWMonitoringStatus *s = &d->status;
    char buf[128];

    // ========================================================================
    // [ STATUS ]
    // ========================================================================
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", "[ STATUS ]");
    
    snprintf(buf, sizeof(buf), "%s   (raw=%" PRIu64 ")", fmt_ver(s->A664_SW_VERSION), s->A664_SW_VERSION);
    printf("║  %-30s : %-74s ║\n", "SW_VERSION", buf);
    
    snprintf(buf, sizeof(buf), "%s   (raw=%" PRIu64 ")", fmt_ver(s->A664_SW_ES_VERSION), s->A664_SW_ES_VERSION);
    printf("║  %-30s : %-74s ║\n", "SW_ES_VERSION", buf);
    
    printf("║  %-30s : %-74u ║\n", "DEVICE_ID", s->A664_SW_DEVICE_ID);
    printf("║  %-30s : %-74u ║\n", "PORT_NUM", s->A664_SW_PORT_NUM);
    printf("║  %-30s : %-74u ║\n", "CONFIG_ID", s->A664_SW_CONFIG_ID);
    printf("║  %-30s : %-74u ║\n", "HEARTBEAT", s->A664_SW_HEARTBEAT);
    printf("║  %-30s : %-74u ║\n", "CURRENT_MODE", s->A664_SW_CURRENT_MODE);
    printf("║  %-30s : %-74u ║\n", "TOKEN_BUCKET", s->A664_SW_TOKEN_BUCKET_STATUS);
    printf("║  %-30s : %-74u ║\n", "AUTOMAC_UPDATE", s->A664_SW_AUTOMAC_UPDATE_STATUS);
    printf("║  %-30s : %-74u ║\n", "UPSTREAM_MODE", s->A664_SW_UPSTREAM_MODE_STATUS);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "VENDOR_TYPE", (uint64_t)s->A664_SW_VENDOR_TYPE);
    
    snprintf(buf, sizeof(buf), "%s   (raw=%u)",
             fmt_temp((int32_t)(int16_t)s->A664_SW_TEMPERATURE), s->A664_SW_TEMPERATURE);
    printf("║  %-30s : %-74s ║\n", "TEMPERATURE", buf);
    
    snprintf(buf, sizeof(buf), "%s   (raw=%u)", fmt_vcc((uint32_t)s->A664_SW_INTERNAL_VOLTAGE), s->A664_SW_INTERNAL_VOLTAGE);
    printf("║  %-30s : %-74s ║\n", "INTERNAL_VOLTAGE", buf);
    
    snprintf(buf, sizeof(buf), "%s   (raw=%" PRIu64 ")",
             fmt_xcvr_temp(s->A664_SW_TRANSCEIVER_TEMP), s->A664_SW_TRANSCEIVER_TEMP);
    printf("║  %-30s : %-74s ║\n", "TRANSCEIVER_TEMP", buf);

    snprintf(buf, sizeof(buf), "%s   (raw=%" PRIu64 ")",
             fmt_xcvr_temp(s->A664_SW_SHARED_TRANSCEIVER_TEMP), s->A664_SW_SHARED_TRANSCEIVER_TEMP);
    printf("║  %-30s : %-74s ║\n", "SHARED_XCVR_TEMP", buf);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "TX_TOTAL", s->A664_SW_TOT_TX_DATA_NUM);
    printf("║  %-30s : %-74" PRIu64 " ║\n", "RX_TOTAL", s->A664_SW_TOT_RX_DATA_NUM);
    
    snprintf(buf, sizeof(buf), "%" PRIu64 " s + %" PRIu64 " ns", s->A664_SW_TIME_OF_DAY_S, s->A664_SW_TIME_OF_DAY_NS);
    printf("║  %-30s : %-74s ║\n", "TIME_OF_DAY", buf);

    // ========================================================================
    // [ PORTS ] (Alt Tablo)
    // ========================================================================
    hr();
    snprintf(buf, sizeof(buf), "[ PORTS ]  (link=0 ve tüm sayaçları sıfır olanlar gizlendi)");
    printf("║  " C_BOLD C_CYAN "%-107s" C_RESET " ║\n", buf);
    
    // Alt Tablo Başlıkları
    printf("║  " C_BOLD "%-4s" C_RESET " │ " C_BOLD "%-4s" C_RESET " │ " C_BOLD "%-3s" C_RESET " │ " C_BOLD "%-3s" C_RESET " │ "
           C_BOLD "%-20s" C_RESET " │ " C_BOLD "%-20s" C_RESET " │ " C_BOLD "%-16s" C_RESET " │ " C_BOLD "%-16s" C_RESET " ║\n",
           "Port", "ID", "Lnk", "BIT", "TX Frames", "RX Frames", "CRC Errors", "Max Delay Errs");
    
    // İnce ara çizgi
    printf("║ ──────┼──────┼─────┼─────┼──────────────────────┼──────────────────────┼──────────────────┼────────────────── ║\n");

    int any = 0;
    for (unsigned i = 0; i < (unsigned)A664_SW_MAX_PORT_COUNT; i++) {
        const a664SWMonitoringPort *p = &d->port[i];
        
        // Port boşta mı kontrolü (Ağ trafiği yoksa ve link down ise çizme)
        uint64_t sum = p->A664_SW_CRC_ERR_CNT | p->A664_SW_TX_FRAME_CNT |
                       p->A664_SW_RX_FRAME_CNT | p->A664_SW_MAC_ERR_CNT |
                       p->A664_SW_TOKEN_ERR_CNT | p->A664_SW_MAX_DELAY_ERR_CNT;
                       
        if (p->A664_SW_PORT_LINK == 0 && sum == 0) continue;
        any = 1;
        
        // Port verilerini tablo hücresine oturtuyoruz
        printf("║  P%-3u │ %-4" PRIu64 " │ %-3u │ %-3u │ %-20" PRIu64 " │ %-20" PRIu64 " │ %-16" PRIu64 " │ %-16" PRIu64 " ║\n",
               i, p->A664_SW_PORT_ID, p->A664_SW_PORT_LINK, p->A664_SW_BIT_STATUS,
               p->A664_SW_TX_FRAME_CNT, p->A664_SW_RX_FRAME_CNT,
               p->A664_SW_CRC_ERR_CNT, p->A664_SW_MAX_DELAY_ERR_CNT);
    }
    
    if (!any) {
        printf("║  " C_DIM "%-107s" C_RESET " ║\n", "(All 12 ports idle)");
    }
    
    table_footer();
}
#pragma GCC diagnostic pop
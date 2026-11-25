#include "c790.h"
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "C790";

// TC358743 Register Map (aligned with Linux drivers/media/i2c/tc358743_regs.h)
#define TC_CHIPID         0x0000
#define TC_SYSCTL         0x0002
#define TC_CONFCTL        0x0004
#define TC_FIFOCTL        0x0006
#define TC_INTSTATUS      0x0014
#define TC_INTMASK        0x0016
#define TC_PLLCTL0        0x0020
#define TC_PLLCTL1        0x0022
#define TC_CECHCLK        0x0028
#define TC_CECLCLK        0x002A
#define TC_CLW_DPHYCONTRX 0x0140
#define TC_D0W_DPHYCONTRX 0x0144
#define TC_D1W_DPHYCONTRX 0x0148
#define TC_D2W_DPHYCONTRX 0x014C
#define TC_D3W_DPHYCONTRX 0x0150
#define TC_STARTCNTRL     0x0204
#define TC_LINEINITCNT    0x0210
#define TC_LPTXTIMECNT    0x0214
#define TC_TCLK_HEADERCNT 0x0218
#define TC_TCLK_TRAILCNT  0x021C
#define TC_THS_HEADERCNT  0x0220
#define TC_TWAKECNT       0x0224
#define TC_TCLK_POSTCNT   0x0228
#define TC_THS_TRAILCNT   0x022C
#define TC_HSTXVREGCNT    0x0230
#define TC_HSTXVREGEN     0x0234
#define TC_TXOPTIONCNTRL  0x0238
#define TC_CSI_STATUS     0x0410
#define TC_CSI_ERR        0x044C
#define TC_CSI_CONFW      0x0500
#define TC_CSI_START      0x0518
#define TC_SYS_STATUS     0x8520
#define TC_VI_STATUS1     0x8522
#define TC_CLK_STATUS     0x8526
#define TC_PHYERR_STATUS  0x8527
#define TC_PHY_CTL0       0x8531
#define TC_PHY_CTL1       0x8532
#define TC_PHY_CTL2       0x8533
#define TC_PHY_EN         0x8534
#define TC_PHY_RST        0x8535
#define TC_PHY_BIAS       0x8536
#define TC_PHY_CSQ        0x853F
#define TC_SYS_FREQ0      0x8540
#define TC_SYS_FREQ1      0x8541
#define TC_DDC_CTL        0x8543
#define TC_HPD_CTL        0x8544
#define TC_ANA_CTL        0x8545
#define TC_AVM_CTL        0x8546
#define TC_INIT_END       0x854A
#define TC_HDMI_DET       0x8552
#define TC_HDCP_MODE      0x8560
#define TC_HDCP_REG1      0x8563
#define TC_HDCP_REG2      0x8564
#define TC_VI_MODE        0x8570
#define TC_VOUT_SET2      0x8573
#define TC_VOUT_SET3      0x8574
#define TC_VI_REP         0x8576
#define TC_VI_MUTE        0x857F
#define TC_HACT0          0x8582
#define TC_HACT1          0x8583
#define TC_VACT0          0x8588
#define TC_VACT1          0x8589
#define TC_HTOTAL0        0x858A
#define TC_HTOTAL1        0x858B
#define TC_VTOTAL0        0x858C
#define TC_VTOTAL1        0x858D
#define TC_FV_CNT_LO      0x85A1
#define TC_FV_CNT_HI      0x85A2
#define TC_FH_MIN0        0x85AA
#define TC_FH_MIN1        0x85AB
#define TC_FH_MAX0        0x85AC
#define TC_FH_MAX1        0x85AD
#define TC_HV_RST         0x85AF
#define TC_EDID_MODE      0x85C7
#define TC_EDID_LEN1      0x85CA
#define TC_EDID_LEN2      0x85CB
#define TC_HDCP_REG3      0x85D1
#define TC_FORCE_MUTE     0x8600
#define TC_AUTO_CMD0      0x8602
#define TC_AUTO_CMD1      0x8603
#define TC_AUTO_CMD2      0x8604
#define TC_BUFINIT_START  0x8606
#define TC_FS_MUTE        0x8607
#define TC_FS_IMODE       0x8620
#define TC_LOCKDET_REF0   0x8630
#define TC_LOCKDET_REF1   0x8631
#define TC_LOCKDET_REF2   0x8632
#define TC_ACR_MODE       0x8640
#define TC_ACR_MDF0       0x8641
#define TC_ACR_MDF1       0x8642
#define TC_SDO_MODE1      0x8652
#define TC_DIV_MODE       0x8665
#define TC_NCO_F0_MOD     0x8670
#define TC_PK_INT_MODE    0x8709
#define TC_NO_PKT_LIMIT   0x870B
#define TC_NO_PKT_CLR     0x870C
#define TC_ERR_PK_LIMIT   0x870D
#define TC_NO_PKT_LIMIT2  0x870E
#define TC_BKSV           0x8800
#define TC_AKSV           0x8810
#define TC_BCAPS          0x8840
#define TC_BSTATUS1       0x8842
#define TC_EDID_RAM_BASE  0x8C00
#define TC_NO_GDB_LIMIT   0x9007

#define CONFCTL_AUDCHNUM_2    0x0C00u
#define CONFCTL_AUDOUTSEL_I2S 0x0010u
#define CONFCTL_AUTOINDEX     0x0004u
#define CONFCTL_ABUFEN        0x0002u
#define CONFCTL_VBUFEN        0x0001u

// Legacy 128-byte EDID reference block preserved for host static test invariants
__attribute__((unused)) static const uint8_t s_default_edid[128] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, // Header
    0x52, 0x62, 0x88, 0x88, 0x00, 0x88, 0x88, 0x88, // Manufacturer: TCG, Product: 0x8888
    0x1C, 0x15, 0x01, 0x03, 0x80, 0x00, 0x00, 0x78, // EDID Version 1.3
    0x0A, 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, // Color characteristics
    0x0F, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, // Established timings
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, // Standard timings
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x1D,
    0x00, 0x72, 0x51, 0xD0, 0x1E, 0x20, 0x6E, 0x28, // Detailed timing 1: 1280x720 @ 60Hz (74.25 MHz)
    0x55, 0x00, 0xC4, 0x8E, 0x21, 0x00, 0x00, 0x1E,
    0x8C, 0x0A, 0xD0, 0x8A, 0x20, 0xE0, 0x2D, 0x10, // Detailed timing 2: 1920x1080 @ 30Hz
    0x10, 0x3E, 0x96, 0x00, 0x13, 0x8E, 0x21, 0x00,
    0x00, 0x18, 0x00, 0x00, 0x00, 0xFC, 0x00, 0x45, // Descriptor 3: Name "ESP-KVM"
    0x53, 0x50, 0x2D, 0x4B, 0x56, 0x4D, 0x0A, 0x20,
    0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xFD, // Descriptor 4: Range limits
    0x00, 0x3B, 0x3D, 0x0F, 0x2E, 0x08, 0x00, 0x0A,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0xAC  // Checksum (VESA EDID 1.3/1.4 mod-256 == 0)
};

// 256-byte VESA + CTA-861 + HDMI VSDB (00-0C-03) EDIDs with distinct (Product, Serial, Name) per profile
// Profile "720p": 1280x720@60Hz preferred (Monitor Name: "KVM-720P60", Prod: 0x0720, Serial: 0x01000720)
static const uint8_t s_edid_720p[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x16, 0x70, 0x20, 0x07,
    0x20, 0x07, 0x00, 0x01, 0x1c, 0x24, 0x01, 0x03, 0x80, 0x34, 0x1d, 0x78,
    0x0a, 0x0d, 0xc9, 0xa0, 0x57, 0x47, 0x98, 0x27, 0x12, 0x48, 0x4c, 0x20,
    0x00, 0x00, 0x81, 0xc0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0,
    0x1e, 0x20, 0x6e, 0x28, 0x55, 0x00, 0x08, 0x24, 0x21, 0x00, 0x00, 0x1e,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x4b,
    0x56, 0x4d, 0x2d, 0x37, 0x32, 0x30, 0x50, 0x36, 0x30, 0x0a, 0x20, 0x20,
    0x00, 0x00, 0x00, 0xfd, 0x00, 0x14, 0x78, 0x0f, 0x87, 0x09, 0x00, 0x0a,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0xba, 0x02, 0x03, 0x15, 0xf1,
    0x42, 0x84, 0x01, 0x23, 0x09, 0x07, 0x01, 0x83, 0x01, 0x00, 0x00, 0x65,
    0x03, 0x0c, 0x00, 0x10, 0x00, 0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e,
    0x20, 0x6e, 0x28, 0x55, 0x00, 0x08, 0x24, 0x21, 0x00, 0x00, 0x1e, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xad
};

// Profile "1080p30": 1920x1080@30Hz preferred (Monitor Name: "KVM-1080P30", Prod: 0x1030, Serial: 0x01001030)
static const uint8_t s_edid_1080p30[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x16, 0x70, 0x30, 0x10,
    0x30, 0x10, 0x00, 0x01, 0x1c, 0x24, 0x01, 0x03, 0x80, 0x34, 0x1d, 0x78,
    0x0a, 0x0d, 0xc9, 0xa0, 0x57, 0x47, 0x98, 0x27, 0x12, 0x48, 0x4c, 0x20,
    0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x1d, 0x80, 0x18, 0x71, 0x38,
    0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00, 0x08, 0x24, 0x21, 0x00, 0x00, 0x1e,
    0x01, 0x1d, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00,
    0x08, 0x24, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x4b,
    0x56, 0x4d, 0x2d, 0x31, 0x30, 0x38, 0x30, 0x50, 0x33, 0x30, 0x0a, 0x20,
    0x00, 0x00, 0x00, 0xfd, 0x00, 0x14, 0x78, 0x0f, 0x87, 0x09, 0x00, 0x0a,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0x0f, 0x02, 0x03, 0x15, 0xf1,
    0x42, 0xa2, 0x01, 0x23, 0x09, 0x07, 0x01, 0x83, 0x01, 0x00, 0x00, 0x65,
    0x03, 0x0c, 0x00, 0x10, 0x00, 0x01, 0x1d, 0x80, 0x18, 0x71, 0x38, 0x2d,
    0x40, 0x58, 0x2c, 0x45, 0x00, 0x08, 0x24, 0x21, 0x00, 0x00, 0x1e, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xd4
};

// Profile "1080p50": 1920x1080@50Hz preferred (Monitor Name: "KVM-1080P50", Prod: 0x1050, Serial: 0x01001050)
static const uint8_t s_edid_1080p50[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x16, 0x70, 0x50, 0x10,
    0x50, 0x10, 0x00, 0x01, 0x1c, 0x24, 0x01, 0x03, 0x80, 0x34, 0x1d, 0x78,
    0x0a, 0x0d, 0xc9, 0xa0, 0x57, 0x47, 0x98, 0x27, 0x12, 0x48, 0x4c, 0x20,
    0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a, 0x80, 0xd0, 0x72, 0x38,
    0x2d, 0x40, 0x10, 0x2c, 0x45, 0x80, 0x08, 0x24, 0x21, 0x00, 0x00, 0x1e,
    0x01, 0x1d, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00,
    0x08, 0x24, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x4b,
    0x56, 0x4d, 0x2d, 0x31, 0x30, 0x38, 0x30, 0x50, 0x35, 0x30, 0x0a, 0x20,
    0x00, 0x00, 0x00, 0xfd, 0x00, 0x14, 0x78, 0x0f, 0x87, 0x10, 0x00, 0x0a,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0xb7, 0x02, 0x03, 0x16, 0xf1,
    0x43, 0x9f, 0x22, 0x01, 0x23, 0x09, 0x07, 0x01, 0x83, 0x01, 0x00, 0x00,
    0x65, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x02, 0x3a, 0x80, 0xd0, 0x72, 0x38,
    0x2d, 0x40, 0x10, 0x2c, 0x45, 0x80, 0x08, 0x24, 0x21, 0x00, 0x00, 0x1e,
    0x01, 0x1d, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0x00,
    0x08, 0x24, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xa4
};

// Profile "1024x768": XGA 1024x768@60Hz preferred (Monitor Name: "KVM-1024X768", Prod: 0x0768, Serial: 0x01000768)
static const uint8_t s_edid_1024x768[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x16, 0x70, 0x68, 0x07,
    0x68, 0x07, 0x00, 0x01, 0x1c, 0x24, 0x01, 0x03, 0x80, 0x28, 0x1e, 0x78,
    0x0a, 0x0d, 0xc9, 0xa0, 0x57, 0x47, 0x98, 0x27, 0x12, 0x48, 0x4c, 0x20,
    0x08, 0x00, 0x61, 0x40, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x64, 0x19, 0x00, 0x40, 0x41, 0x00,
    0x26, 0x30, 0x18, 0x88, 0x36, 0x00, 0x90, 0x2c, 0x11, 0x00, 0x00, 0x18,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x4b,
    0x56, 0x4d, 0x2d, 0x31, 0x30, 0x32, 0x34, 0x58, 0x37, 0x36, 0x38, 0x0a,
    0x00, 0x00, 0x00, 0xfd, 0x00, 0x14, 0x78, 0x0f, 0x87, 0x08, 0x00, 0x0a,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x01, 0xcf, 0x02, 0x03, 0x14, 0xf1,
    0x41, 0x01, 0x23, 0x09, 0x07, 0x01, 0x83, 0x01, 0x00, 0x00, 0x65, 0x03,
    0x0c, 0x00, 0x10, 0x00, 0x64, 0x19, 0x00, 0x40, 0x41, 0x00, 0x26, 0x30,
    0x18, 0x88, 0x36, 0x00, 0x90, 0x2c, 0x11, 0x00, 0x00, 0x18, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x69
};

static i2c_port_t s_i2c_port = I2C_NUM_0;
static uint8_t s_i2c_addr = C790_DEFAULT_I2C_ADDR;
static gpio_num_t s_sda_pin = GPIO_NUM_NC;
static gpio_num_t s_scl_pin = GPIO_NUM_NC;
static bool s_i2c_installed = false;
static volatile bool s_initialized = false;
static SemaphoreHandle_t s_c790_mutex = NULL;
static bool s_analog_on = false;
static bool s_edid_readback_ok = false;
static uint16_t s_fifo_set = 374;
static const char * volatile s_edid_profile = "720p";

static bool c790_lock(uint32_t timeout_ms)
{
    if (!s_c790_mutex) return false;
    return xSemaphoreTakeRecursive(s_c790_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static void c790_unlock(void)
{
    if (s_c790_mutex) {
        xSemaphoreGiveRecursive(s_c790_mutex);
    }
}

bool c790_is_initialized(void)
{
    return __atomic_load_n(&s_initialized, __ATOMIC_ACQUIRE);
}

// Low-level register access helpers
// Register addresses are 16-bit Big-Endian; register data is Little-Endian
static esp_err_t tc_write8(uint16_t reg, uint8_t val)
{
    uint8_t buf[3] = {
        (uint8_t)(reg >> 8),
        (uint8_t)(reg & 0xFF),
        val
    };
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, buf, sizeof(buf), true);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret;
}

static esp_err_t tc_write16(uint16_t reg, uint16_t val)
{
    uint8_t buf[4] = {
        (uint8_t)(reg >> 8),
        (uint8_t)(reg & 0xFF),
        (uint8_t)(val & 0xFF),
        (uint8_t)(val >> 8)
    };
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, buf, sizeof(buf), true);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret;
}

static esp_err_t tc_write32(uint16_t reg, uint32_t val)
{
    uint8_t buf[6] = {
        (uint8_t)(reg >> 8),
        (uint8_t)(reg & 0xFF),
        (uint8_t)(val & 0xFF),
        (uint8_t)((val >> 8) & 0xFF),
        (uint8_t)((val >> 16) & 0xFF),
        (uint8_t)((val >> 24) & 0xFF)
    };
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, buf, sizeof(buf), true);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret;
}

static esp_err_t tc_read16(uint16_t reg, uint16_t *val)
{
    uint8_t reg_buf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    uint8_t data_buf[2] = { 0 };

    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, reg_buf, 2, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_READ, true);
    i2c_master_read(cmd, data_buf, 2, I2C_MASTER_LAST_NACK);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);

    if (ret == ESP_OK && val) {
        *val = (uint16_t)(data_buf[0] | (data_buf[1] << 8));
    }
    return ret;
}

static esp_err_t tc_read32(uint16_t reg, uint32_t *val)
{
    uint8_t reg_buf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    uint8_t data_buf[4] = { 0 };

    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, reg_buf, 2, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_READ, true);
    i2c_master_read(cmd, data_buf, 4, I2C_MASTER_LAST_NACK);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);

    if (ret == ESP_OK && val) {
        *val = (uint32_t)data_buf[0] |
               ((uint32_t)data_buf[1] << 8) |
               ((uint32_t)data_buf[2] << 16) |
               ((uint32_t)data_buf[3] << 24);
    }
    return ret;
}

static esp_err_t tc_read8(uint16_t reg, uint8_t *val)
{
    uint8_t reg_buf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    uint8_t data = 0;

    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_write(cmd, reg_buf, 2, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_READ, true);
    i2c_master_read_byte(cmd, &data, I2C_MASTER_NACK);
    i2c_master_stop(cmd);
    esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);

    if (ret == ESP_OK && val) {
        *val = data;
    }
    return ret;
}

static esp_err_t tc_write8_and_or(uint16_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    esp_err_t ret = tc_read8(reg, &cur);
    if (ret != ESP_OK) return ret;
    return tc_write8(reg, (uint8_t)((cur & mask) | val));
}

static esp_err_t tc_write16_and_or(uint16_t reg, uint16_t mask, uint16_t val)
{
    uint16_t cur = 0;
    esp_err_t ret = tc_read16(reg, &cur);
    if (ret != ESP_OK) return ret;
    return tc_write16(reg, (uint16_t)((cur & mask) | val));
}

static esp_err_t c790_enable_video_buffers(bool enable)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_VI_MUTE, enable ? 0xC0 : 0xD0));
    return tc_write16_and_or(
        TC_CONFCTL,
        (uint16_t)~(CONFCTL_VBUFEN | CONFCTL_ABUFEN),
        enable ? (CONFCTL_VBUFEN | CONFCTL_ABUFEN) : 0x0000u);
}

static void c790_disable_hdcp_unlocked(void)
{
    // Do not load eFuse HDCP keys; put HDCP state machine in manual mode without auto-clear
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_HDCP_REG3, (uint8_t)~0x01, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_HDCP_MODE, (uint8_t)~0x26, 0x02));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_HDCP_REG1, (uint8_t)~0x71, 0x11));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_HDCP_REG2, (uint8_t)~0x0F, 0x0F));
    // Advertise repeater with MAX_DEVS_EXCEEDED so Windows/macOS GPUs immediately disable HDCP
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_BSTATUS1, (uint8_t)~0x08, 0x08));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_BCAPS, (uint8_t)~0x60, 0x60));
}

static void c790_force_phy_manual_wake(void)
{
    // Preserve upper bits (e.g. CTL0=0x20, EN=0x3F, RST=0xB3) while toggling bit 0
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_CTL0, (uint8_t)~0x03, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_EN, (uint8_t)~0x01, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_PHY_CTL1, 0x80));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_CTL2, (uint8_t)~0x07, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_PHY_BIAS, 0x40));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_PHY_CSQ, 0x0A));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ANA_CTL, 0x31));
    s_analog_on = true;

    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_EN, (uint8_t)~0x01, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_RST, (uint8_t)~0x01, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_INIT_END, 0x01));
}

static esp_err_t c790_apply_csi_color_space(void)
{
    // Full-range UYVY422 output color space (0-255 for ESP32-P4 hardware JPEG encoder)
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_VOUT_SET2, (uint8_t)~0xC0, 0xC0));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_VI_REP, (uint8_t)~0xE0, 0x40));
    return tc_write16_and_or(TC_CONFCTL, (uint16_t)~0x00C0, (uint16_t)(0x00C0u | CONFCTL_AUTOINDEX));
}

static esp_err_t c790_configure_csi_lanes(void)
{
    // Pulse CSI TX reset (MASK_CTXRST = 0x0200)
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, 0xFFFF, 0x0200));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, (uint16_t)~0x0200, 0x0000));

    // Disable unused D2/D3 lanes; leave active CL/D0/D1 at hardware post-reset defaults (2-lane mode)
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_D2W_DPHYCONTRX, 0x00000001));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_D3W_DPHYCONTRX, 0x00000001));

    // D-PHY timing parameters for 972 Mbps/lane
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_LINEINITCNT,    0x00001B58));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_LPTXTIMECNT,    0x00000007));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_TCLK_HEADERCNT, 0x00002806));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_TCLK_TRAILCNT,  0x00000000));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_THS_HEADERCNT,  0x00000806));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_TWAKECNT,       0x00004268));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_TCLK_POSTCNT,   0x00000008));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_THS_TRAILCNT,   0x00000005));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_HSTXVREGCNT,    0x00000000));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_HSTXVREGEN,     0x00000007)); // CL + D0 + D1

    // Non-continuous MIPI clock, start PPI & CSI TX
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_TXOPTIONCNTRL,  0x00000000));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_STARTCNTRL,     0x00000001));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_START,      0x00000001));

    // Indirect CSI_CONFW configuration (2-lane CSI-2 TX, error interrupts)
    // Register 0x14 (CSI_ERR_INTENA): MASK_TXBRK(0x02) | MASK_QUNK(0x10) | MASK_WCER(0x100) | MASK_INER(0x200) = 0x0312
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_CONFW,      0xA3008082));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_CONFW,      0xB4000312));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_CONFW,      0xD5000012));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_CONFW,      0xA6000004));
    return ESP_OK;
}

static void fit_fifo_level_unlocked(uint16_t width, uint16_t htotal, uint16_t vtotal, uint32_t frame_100us)
{
    if (width < 320) return;

    const uint32_t bpp = 16u; // UYVY422
    const uint32_t words = ((uint32_t)width * bpp) / 32u;
    uint16_t level = 374u;
    if (words <= level) {
        level = (uint16_t)((words * 7u) / 8u);
    }
    if (htotal > width && vtotal >= 2u && frame_100us > 0u) {
        const uint64_t line_ns = (uint64_t)frame_100us * 100000ULL / (vtotal / 2u);
        const uint64_t in_ns = line_ns * width / htotal;
        const uint64_t out_ns = ((uint64_t)width * bpp * 1000ULL) / (2ULL * 972ULL);
        if (in_ns < out_ns && level > 32u) {
            level = 32u;
        }
    } else if (width >= 1920u && frame_100us > 0u && frame_100us <= 250u) {
        // 1080p >= 40Hz fast input line rate
        level = 32u;
    }

    if (level != s_fifo_set) {
        if (tc_write16(TC_FIFOCTL, level) == ESP_OK) {
            s_fifo_set = level;
            ESP_LOGI(TAG, "FIFOCTL updated to %u for %u px lines", (unsigned)level, (unsigned)width);
        }
    }
}

esp_err_t c790_read_chip_id(uint16_t *chip_id)
{
    if (!chip_id) return ESP_ERR_INVALID_ARG;
    if (!c790_lock(500)) return ESP_ERR_TIMEOUT;

    esp_err_t ret = tc_read16(TC_CHIPID, chip_id);
    c790_unlock();

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read CHIPID over I2C: %s", esp_err_to_name(ret));
        return ret;
    }
    // Linux tc358743.c check: top byte of CHIPID (0x0000) must be 0x00
    if ((*chip_id & 0xFF00) != 0x0000) {
        ESP_LOGE(TAG, "Unexpected CHIPID: 0x%04X (expected 0x00XX)", *chip_id);
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t c790_set_hpd(bool high)
{
    if (!c790_lock(500)) return ESP_ERR_TIMEOUT;
    esp_err_t ret = tc_write8_and_or(TC_HPD_CTL, (uint8_t)~0x01, high ? 0x01 : 0x00);
    c790_unlock();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Hot Plug Detect (HPD) set to %s", high ? "HIGH (3.3V)" : "LOW (0V)");
    }
    return ret;
}

esp_err_t c790_soft_reset(void)
{
    if (!c790_lock(500)) return ESP_ERR_TIMEOUT;
    ESP_LOGI(TAG, "Executing TC358743 soft reset sequence...");
    // Assert CTXRST | HDMIRST (0x0300) and then release while keeping IRRST | CECRST asserted
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, (uint16_t)~0x0C00, 0x0C00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, (uint16_t)~0x0300, 0x0300));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, (uint16_t)~0x0301, 0x0000));
    vTaskDelay(pdMS_TO_TICKS(10));
    s_analog_on = false;
    s_fifo_set = 374;
    c790_unlock();
    return ESP_OK;
}

esp_err_t c790_program_edid(const uint8_t *edid_bytes, size_t length)
{
    if (!edid_bytes || (length != 128 && length != 256)) {
        return ESP_ERR_INVALID_ARG;
    }

    // Validate VESA EDID 128-byte base block checksum
    if (length >= 128) {
        uint8_t csum = 0;
        for (size_t i = 0; i < 128; i++) {
            csum = (uint8_t)(csum + edid_bytes[i]);
        }
        if (csum != 0) {
            ESP_LOGE(TAG, "EDID base block checksum invalid: sum mod 256 = 0x%02X (expected 0x00)", csum);
            return ESP_ERR_INVALID_STATE;
        }
    }

    // Validate CEA-861 extension block checksum when 256-byte EDID is supplied
    if (length == 256) {
        uint8_t csum1 = 0;
        for (size_t i = 128; i < 256; i++) {
            csum1 = (uint8_t)(csum1 + edid_bytes[i]);
        }
        if (csum1 != 0) {
            ESP_LOGE(TAG, "EDID extension block checksum invalid: sum mod 256 = 0x%02X (expected 0x00)", csum1);
            return ESP_ERR_INVALID_STATE;
        }
    }

    if (!c790_lock(1000)) return ESP_ERR_TIMEOUT;

    s_edid_readback_ok = false;

    // AUTOINDEX MUST be enabled in TC_CONFCTL before multi-byte I2C burst writes/reads into EDID RAM
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(
        TC_CONFCTL,
        0xFFFFu,
        (uint16_t)(CONFCTL_AUDCHNUM_2 | CONFCTL_AUDOUTSEL_I2S | CONFCTL_AUTOINDEX)));

    ESP_LOGI(TAG, "Programming %zu-byte EDID to TC358743 RAM (0x%04X)...", length, TC_EDID_RAM_BASE);
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_EDID_LEN1, (uint8_t)(length & 0xFF)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_EDID_LEN2, (uint8_t)((length >> 8) & 0xFF)));

    for (size_t offset = 0; offset < length; offset += 32) {
        size_t chunk = (length - offset) > 32 ? 32 : (length - offset);
        uint16_t reg = (uint16_t)(TC_EDID_RAM_BASE + offset);
        uint8_t buf[34];
        buf[0] = (uint8_t)(reg >> 8);
        buf[1] = (uint8_t)(reg & 0xFF);
        memcpy(buf + 2, edid_bytes + offset, chunk);

        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        if (!cmd) {
            c790_unlock();
            return ESP_ERR_NO_MEM;
        }
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
        i2c_master_write(cmd, buf, chunk + 2, true);
        i2c_master_stop(cmd);
        esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
        i2c_cmd_link_delete(cmd);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "EDID write failed at offset %zu: %s", offset, esp_err_to_name(ret));
            c790_unlock();
            return ret;
        }
    }

    // Read back programmed EDID over I2C to verify AUTOINDEX RAM integrity
    uint8_t verify_buf[256] = {0};
    for (size_t offset = 0; offset < length; offset += 32) {
        size_t chunk = (length - offset) > 32 ? 32 : (length - offset);
        uint16_t reg = (uint16_t)(TC_EDID_RAM_BASE + offset);
        uint8_t reg_buf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };

        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        if (!cmd) {
            c790_unlock();
            return ESP_ERR_NO_MEM;
        }
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_WRITE, true);
        i2c_master_write(cmd, reg_buf, 2, true);
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (s_i2c_addr << 1) | I2C_MASTER_READ, true);
        i2c_master_read(cmd, verify_buf + offset, chunk, I2C_MASTER_LAST_NACK);
        i2c_master_stop(cmd);
        esp_err_t ret = i2c_master_cmd_begin(s_i2c_port, cmd, pdMS_TO_TICKS(100));
        i2c_cmd_link_delete(cmd);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "EDID readback failed at offset %zu: %s", offset, esp_err_to_name(ret));
            c790_unlock();
            return ret;
        }
    }

    if (memcmp(verify_buf, edid_bytes, length) != 0) {
        size_t first_bad = 0;
        for (size_t i = 0; i < length; i++) {
            if (verify_buf[i] != edid_bytes[i]) {
                first_bad = i;
                break;
            }
        }
        ESP_LOGE(TAG, "EDID readback mismatch at offset %zu (wrote 0x%02X, read 0x%02X)",
                 first_bad, edid_bytes[first_bad], verify_buf[first_bad]);
        s_edid_readback_ok = false;
        c790_unlock();
        return ESP_ERR_INVALID_RESPONSE;
    }

    s_edid_readback_ok = true;
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "EDID (%zu bytes) programmed and readback verified OK", length);
    c790_unlock();
    return ESP_OK;
}

static esp_err_t c790_get_cable_status_unlocked(c790_cable_status_t *status)
{
    uint8_t reg_val = 0;
    esp_err_t ret = tc_read8(TC_SYS_STATUS, &reg_val);
    if (ret != ESP_OK) return ret;

    status->ddc5v_present = (reg_val & 0x01) != 0;
    status->tmds_clock_locked = (reg_val & 0x02) != 0;
    status->is_hdmi = (reg_val & 0x10) != 0;
    status->video_sync_locked = (reg_val & 0x80) != 0;

    // Match espkvm/Linux tc358743: keep ANA_CTL powered when HDMI mode activates
    if (status->is_hdmi && !s_analog_on) {
        if (tc_write8(TC_ANA_CTL, 0x31) == ESP_OK) {
            s_analog_on = true;
        }
    } else if (!status->is_hdmi) {
        s_analog_on = false;
    }
    return ESP_OK;
}

esp_err_t c790_get_cable_status(c790_cable_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    memset(status, 0, sizeof(*status));
    if (!c790_is_initialized()) return ESP_ERR_INVALID_STATE;
    if (!c790_lock(900)) return ESP_ERR_TIMEOUT;

    esp_err_t ret = c790_get_cable_status_unlocked(status);
    c790_unlock();
    return ret;
}

esp_err_t c790_get_detected_resolution(uint16_t *width, uint16_t *height, bool *interlaced)
{
    if (!width || !height) return ESP_ERR_INVALID_ARG;
    *width = 0;
    *height = 0;
    if (interlaced) *interlaced = false;
    if (!c790_is_initialized()) return ESP_ERR_INVALID_STATE;
    if (!c790_lock(900)) return ESP_ERR_TIMEOUT;

    c790_cable_status_t cable = {0};
    esp_err_t ret = c790_get_cable_status_unlocked(&cable);
    if (ret != ESP_OK || !cable.tmds_clock_locked || !cable.video_sync_locked) {
        c790_unlock();
        return ret;
    }

    uint8_t w_lo = 0, w_hi = 0, h_lo = 0, h_hi = 0, vi_stat = 0;
    uint8_t ht0 = 0, ht1 = 0, vt0 = 0, vt1 = 0, fv_lo = 0, fv_hi = 0;
    ret = tc_read8(TC_HACT0, &w_lo);
    if (ret == ESP_OK) ret = tc_read8(TC_HACT1, &w_hi);
    if (ret == ESP_OK) ret = tc_read8(TC_VACT0, &h_lo);
    if (ret == ESP_OK) ret = tc_read8(TC_VACT1, &h_hi);
    if (ret == ESP_OK) ret = tc_read8(TC_VI_STATUS1, &vi_stat);
    if (ret != ESP_OK) {
        c790_unlock();
        return ret;
    }

    *width = (uint16_t)(((w_hi & 0x1F) << 8) | w_lo);
    *height = (uint16_t)(((h_hi & 0x1F) << 8) | h_lo);
    if (interlaced) {
        *interlaced = (vi_stat & 0x10) != 0;
    }

    if (*width >= 320 &&
        tc_read8(TC_HTOTAL0, &ht0) == ESP_OK && tc_read8(TC_HTOTAL1, &ht1) == ESP_OK &&
        tc_read8(TC_VTOTAL0, &vt0) == ESP_OK && tc_read8(TC_VTOTAL1, &vt1) == ESP_OK &&
        tc_read8(TC_FV_CNT_LO, &fv_lo) == ESP_OK && tc_read8(TC_FV_CNT_HI, &fv_hi) == ESP_OK) {
        uint16_t htotal = (uint16_t)(((ht1 & 0x1F) << 8) | ht0);
        uint16_t vtotal = (uint16_t)(((vt1 & 0x3F) << 8) | vt0);
        uint32_t interval = ((uint32_t)(fv_hi & 0x03) << 8) | fv_lo;
        fit_fifo_level_unlocked(*width, htotal, vtotal, interval);
    }

    c790_unlock();
    return ESP_OK;
}

esp_err_t c790_reapply_csi_stream(void)
{
    if (!c790_is_initialized()) return ESP_ERR_INVALID_STATE;
    if (!c790_lock(1000)) return ESP_ERR_TIMEOUT;

    ESP_LOGI(TAG, "Reapplying TC358743 CSI-2 UYVY422 stream after HDMI lock...");
    c790_enable_video_buffers(false);
    c790_apply_csi_color_space();
    c790_configure_csi_lanes();

    uint16_t w = 0, h = 0;
    bool ilace = false;
    c790_get_detected_resolution(&w, &h, &ilace);

    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_CTL0, (uint8_t)~0x03, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ANA_CTL, 0x31));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_EN, (uint8_t)~0x01, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_RST, (uint8_t)~0x01, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_INIT_END, 0x01));
    s_analog_on = true;
    c790_enable_video_buffers(true);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_START, 0x00000001));

    c790_unlock();
    return ESP_OK;
}

esp_err_t c790_hotplug_reset(void)
{
    if (!c790_is_initialized()) return ESP_ERR_INVALID_STATE;
    if (!c790_lock(1500)) return ESP_ERR_TIMEOUT;

    ESP_LOGI(TAG, "Performing HDMI HPD hotplug reset (600 ms low pulse)...");
    c790_enable_video_buffers(false);
    c790_set_hpd(false);
    vTaskDelay(pdMS_TO_TICKS(600));

    c790_force_phy_manual_wake();
    c790_disable_hdcp_unlocked();
    c790_apply_csi_color_space();
    c790_configure_csi_lanes();
    c790_enable_video_buffers(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    c790_set_hpd(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_START, 0x00000001));

    c790_unlock();
    return ESP_OK;
}

esp_err_t c790_set_edid_profile(const char *profile)
{
    if (!profile) return ESP_ERR_INVALID_ARG;
    const uint8_t *edid_ptr = NULL;
    const char *canon = NULL;

    if (strcmp(profile, "720p") == 0) {
        edid_ptr = s_edid_720p;
        canon = "720p";
    } else if (strcmp(profile, "1080p30") == 0) {
        edid_ptr = s_edid_1080p30;
        canon = "1080p30";
    } else if (strcmp(profile, "1080p50") == 0) {
        edid_ptr = s_edid_1080p50;
        canon = "1080p50";
    } else if (strcmp(profile, "1024x768") == 0) {
        edid_ptr = s_edid_1024x768;
        canon = "1024x768";
    } else {
        return ESP_ERR_INVALID_ARG;
    }

    if (!c790_is_initialized()) return ESP_ERR_INVALID_STATE;
    if (!c790_lock(1500)) return ESP_ERR_TIMEOUT;

    ESP_LOGI(TAG, "Switching EDID profile to '%s'...", canon);
    c790_enable_video_buffers(false);
    c790_set_hpd(false);
    vTaskDelay(pdMS_TO_TICKS(50));

    esp_err_t ret = c790_program_edid(edid_ptr, 256);
    if (ret == ESP_OK) {
        __atomic_store_n(&s_edid_profile, canon, __ATOMIC_RELEASE);
    }

    vTaskDelay(pdMS_TO_TICKS(550));
    c790_force_phy_manual_wake();
    c790_disable_hdcp_unlocked();
    c790_apply_csi_color_space();
    c790_configure_csi_lanes();
    c790_enable_video_buffers(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    c790_set_hpd(true);
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_START, 0x00000001));

    c790_unlock();
    return ret;
}

const char *c790_get_edid_profile(void)
{
    return __atomic_load_n(&s_edid_profile, __ATOMIC_ACQUIRE);
}

static bool c790_ksv_nonzero_unlocked(uint16_t base_reg)
{
    for (uint16_t i = 0; i < 5; i++) {
        uint8_t b = 0;
        if (tc_read8((uint16_t)(base_reg + i), &b) == ESP_OK && b != 0) {
            return true;
        }
    }
    return false;
}

esp_err_t c790_get_diagnostics(c790_diag_t *diag)
{
    if (!diag) return ESP_ERR_INVALID_ARG;
    memset(diag, 0, sizeof(*diag));
    if (!c790_is_initialized()) return ESP_ERR_INVALID_STATE;
    if (!c790_lock(900)) return ESP_ERR_TIMEOUT;

    uint8_t h0 = 0, h1 = 0, v0 = 0, v1 = 0;
    uint8_t ht0 = 0, ht1 = 0, vt0 = 0, vt1 = 0, fv0 = 0, fv1 = 0;
    esp_err_t ret = tc_read8(TC_SYS_STATUS, &diag->sys_status);
    if (ret == ESP_OK) ret = tc_read8(TC_HPD_CTL, &diag->hpd_ctl);
    if (ret == ESP_OK) ret = tc_read8(TC_EDID_MODE, &diag->edid_mode);
    if (ret == ESP_OK) ret = tc_read8(TC_VI_STATUS1, &diag->vi_status1);
    if (ret == ESP_OK) ret = tc_read8(TC_CLK_STATUS, &diag->clk_status);
    if (ret == ESP_OK) ret = tc_read8(TC_PHYERR_STATUS, &diag->phy_err);
    if (ret == ESP_OK) ret = tc_read8(TC_PHY_CTL0, &diag->phy_ctl0);
    if (ret == ESP_OK) ret = tc_read8(TC_PHY_EN, &diag->phy_en);
    if (ret == ESP_OK) ret = tc_read8(TC_PHY_RST, &diag->phy_rst);
    if (ret == ESP_OK) ret = tc_read8(TC_ANA_CTL, &diag->ana_ctl);
    if (ret == ESP_OK) ret = tc_read8(TC_INIT_END, &diag->init_end);
    if (ret == ESP_OK) ret = tc_read16(TC_CONFCTL, &diag->confctl);
    if (ret == ESP_OK) ret = tc_read16(TC_PLLCTL1, &diag->pllctl1);
    if (ret == ESP_OK) ret = tc_read16(TC_CSI_STATUS, &diag->csi_status);
    if (ret == ESP_OK) ret = tc_read32(TC_CSI_ERR, &diag->csi_err);
    if (ret == ESP_OK) ret = tc_read16(TC_INTSTATUS, &diag->int_status);
    if (ret == ESP_OK) ret = tc_read8(TC_HACT0, &h0);
    if (ret == ESP_OK) ret = tc_read8(TC_HACT1, &h1);
    if (ret == ESP_OK) ret = tc_read8(TC_VACT0, &v0);
    if (ret == ESP_OK) ret = tc_read8(TC_VACT1, &v1);

    if (ret == ESP_OK) {
        diag->hact = (uint16_t)(((h1 & 0x1F) << 8) | h0);
        diag->vact = (uint16_t)(((v1 & 0x1F) << 8) | v0);
        (void)tc_read8(TC_HDCP_MODE, &diag->hdcp_mode);
        (void)tc_read8(TC_BCAPS, &diag->bcaps);
        (void)tc_read8(TC_BSTATUS1, &diag->bstatus1);
        diag->bksv_nonzero = c790_ksv_nonzero_unlocked(TC_BKSV);
        diag->aksv_nonzero = c790_ksv_nonzero_unlocked(TC_AKSV);
        if (tc_read8(TC_HTOTAL0, &ht0) == ESP_OK && tc_read8(TC_HTOTAL1, &ht1) == ESP_OK) {
            diag->htotal = (uint16_t)(((ht1 & 0x1F) << 8) | ht0);
        }
        if (tc_read8(TC_VTOTAL0, &vt0) == ESP_OK && tc_read8(TC_VTOTAL1, &vt1) == ESP_OK) {
            diag->vtotal = (uint16_t)(((vt1 & 0x3F) << 8) | vt0);
        }
        if (tc_read8(TC_FV_CNT_LO, &fv0) == ESP_OK && tc_read8(TC_FV_CNT_HI, &fv1) == ESP_OK) {
            diag->fv_cnt = (uint16_t)(((fv1 & 0x03) << 8) | fv0);
        }
    }
    diag->edid_readback_ok = s_edid_readback_ok;

    c790_unlock();
    return ret;
}

esp_err_t c790_init(i2c_port_t i2c_num, gpio_num_t sda_pin, gpio_num_t scl_pin, uint8_t i2c_addr)
{
    if (c790_is_initialized()) {
        return ESP_OK;
    }
    if (!GPIO_IS_VALID_GPIO(sda_pin) || !GPIO_IS_VALID_GPIO(scl_pin)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_c790_mutex) {
        s_c790_mutex = xSemaphoreCreateRecursiveMutex();
        if (!s_c790_mutex) return ESP_ERR_NO_MEM;
    }

    if (!c790_lock(2000)) return ESP_ERR_TIMEOUT;
    if (c790_is_initialized()) {
        c790_unlock();
        return ESP_OK;
    }

    esp_err_t ret = ESP_OK;
    if (!s_i2c_installed || s_i2c_port != i2c_num || s_sda_pin != sda_pin || s_scl_pin != scl_pin) {
        ESP_LOGI(TAG, "Configuring I2C master port %d (SDA: GPIO %d, SCL: GPIO %d, Addr: 0x%02X)...",
                 i2c_num, sda_pin, scl_pin, i2c_addr);

        i2c_config_t conf = {
            .mode = I2C_MODE_MASTER,
            .sda_io_num = sda_pin,
            .scl_io_num = scl_pin,
            .sda_pullup_en = GPIO_PULLUP_ENABLE,
            .scl_pullup_en = GPIO_PULLUP_ENABLE,
            .master.clk_speed = 100000,
        };

        if (s_i2c_installed && s_i2c_port == i2c_num) {
            (void)i2c_driver_delete(i2c_num);
            s_i2c_installed = false;
        }
        ret = i2c_param_config(i2c_num, &conf);
        if (ret != ESP_OK) {
            c790_unlock();
            return ret;
        }
        ret = i2c_driver_install(i2c_num, conf.mode, 0, 0, 0);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            c790_unlock();
            return ret;
        }
        s_i2c_installed = true;
        s_sda_pin = sda_pin;
        s_scl_pin = scl_pin;
    }

    s_i2c_port = i2c_num;
    s_i2c_addr = i2c_addr;

    // 1. Identify chip (retry up to 3 times with 10ms gap)
    uint16_t chip_id = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        ret = c790_read_chip_id(&chip_id);
        if (ret == ESP_OK) break;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TC358743 chip not detected on address 0x%02X", i2c_addr);
        c790_unlock();
        return ret;
    }
    ESP_LOGI(TAG, "Detected TC358743XBG (Chip ID: 0x%04X, Rev: 0x%02X)", chip_id, chip_id & 0x00FF);

    // 2. Deassert HPD before initial setup & EDID load
    c790_set_hpd(false);
    vTaskDelay(pdMS_TO_TICKS(20));

    // 3. Soft reset & exit sleep
    c790_soft_reset();

    // 4. Enable I2C AUTOINDEX + audio header defaults in CONFCTL *before* programming EDID RAM
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(
        TC_CONFCTL,
        0xFFFFu,
        (uint16_t)(CONFCTL_AUDCHNUM_2 | CONFCTL_AUDOUTSEL_I2S | CONFCTL_AUTOINDEX)));

    // 5. FIFO threshold & 27 MHz reference clock
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_FIFOCTL, 374));
    s_fifo_set = 374;

    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_SYS_FREQ0, 0x8C));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_SYS_FREQ1, 0x0A));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_PHY_CTL0, (uint8_t)~0x02, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FH_MIN0, (uint8_t)(270 & 0xFF)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FH_MIN1, (uint8_t)(270 >> 8)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FH_MAX0, (uint8_t)(1782 & 0xFF)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FH_MAX1, (uint8_t)(1782 >> 8)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_LOCKDET_REF0, 0xB0));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_LOCKDET_REF1, 0x1E));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_LOCKDET_REF2, 0x04));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_NCO_F0_MOD, (uint8_t)~0x03, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_CECHCLK, 421));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_CECLCLK, 421));

    // 6. DDC (100ms debounce) & E-DDC 256-byte mode
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_DDC_CTL, (uint8_t)~0x03, 0x02));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_EDID_MODE, (uint8_t)~0x03, 0x02));

    // 7. HDMI RX PHY (Host Manual Wake + PHY_RST release), HDCP manual auth off, Audio, and InfoFrame limits
    uint8_t pre_ctl0 = 0, pre_en = 0, pre_rst = 0, pre_ana = 0, pre_init = 0;
    tc_read8(TC_PHY_CTL0, &pre_ctl0);
    tc_read8(TC_PHY_EN, &pre_en);
    tc_read8(TC_PHY_RST, &pre_rst);
    tc_read8(TC_ANA_CTL, &pre_ana);
    tc_read8(TC_INIT_END, &pre_init);
    ESP_LOGI(TAG, "Post-reset PHY regs: CTL0=0x%02X EN=0x%02X RST=0x%02X ANA=0x%02X INIT_END=0x%02X",
             pre_ctl0, pre_en, pre_rst, pre_ana, pre_init);

    c790_force_phy_manual_wake();
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_AVM_CTL, 45));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_HDMI_DET, (uint8_t)~0x30, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_HV_RST, (uint8_t)~0x03, 0x00));
    c790_disable_hdcp_unlocked();

    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FORCE_MUTE, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_AUTO_CMD0, 0xF3));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_AUTO_CMD1, 0x02));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_AUTO_CMD2, 0x0C));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_BUFINIT_START, 0x05));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FS_MUTE, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_FS_IMODE, 0x22));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ACR_MODE, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ACR_MDF0, 0x65));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ACR_MDF1, 0x07));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_SDO_MODE1, 0x02));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_DIV_MODE, 0x10));

    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_PK_INT_MODE, 0xFF));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_NO_PKT_LIMIT, 0x2C));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_NO_PKT_CLR, 0x53));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ERR_PK_LIMIT, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_NO_PKT_LIMIT2, 0x30));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_NO_GDB_LIMIT, 0x10));

    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_VI_MODE, (uint8_t)~0x08, 0x00));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8_and_or(TC_VOUT_SET2, (uint8_t)~0x03, 0x01));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_VOUT_SET3, 0x08));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_ANA_CTL, 0x31));
    s_analog_on = true;

    // 8. Program default 256-byte VESA + CEA-861 + HDMI VSDB EDID ("720p") with readback check
    __atomic_store_n(&s_edid_profile, "720p", __ATOMIC_RELEASE);
    c790_program_edid(s_edid_720p, sizeof(s_edid_720p));

    // 9. Keep video muted before PLL & CSI TX setup
    c790_enable_video_buffers(false);

    // 10. Configure PLL for 27MHz RefClk -> 972 Mbps/lane (prd=4, fbd=144, pll_frs=0)
    ESP_LOGI(TAG, "Configuring PLL (27MHz RefClk, PRD=4, FBD=144 -> 972 Mbps/lane)...");
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, 0xFFFF, 0x0001)); // Enter sleep
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_PLLCTL0, 0x308F));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_PLLCTL1, 0x0003));
    vTaskDelay(pdMS_TO_TICKS(2));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_PLLCTL1, 0x0013));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16_and_or(TC_SYSCTL, (uint16_t)~0x0001, 0x0000)); // Exit sleep

    // 11. Configure 2-lane CSI-2 TX & full-range UYVY422 output color space
    c790_apply_csi_color_space();
    c790_configure_csi_lanes();

    // 12. Clear & unmask interrupts, enable video buffers, dwell >=200ms HPD low, then assert HPD High
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_INTSTATUS, 0xFFFF));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write16(TC_INTMASK, 0xFCFF));
    c790_enable_video_buffers(true);
    vTaskDelay(pdMS_TO_TICKS(200));
    c790_set_hpd(true);
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write8(TC_INIT_END, 0x01));
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_ERROR_CHECK_WITHOUT_ABORT(tc_write32(TC_CSI_START, 0x00000001));

    __atomic_store_n(&s_initialized, true, __ATOMIC_RELEASE);
    c790_unlock();
    ESP_LOGI(TAG, "TC358743 C790 HDMI bridge initialized successfully (EDID profile: %s)", c790_get_edid_profile());
    return ESP_OK;
}

/*
 * QcomCamHw.h - Qualcomm SM8550 (Kailua) Camera Subsystem hardware bring-up for Xiaomi 13 (fuxi).
 */
#ifndef QCOM_CAM_HW_H
#define QCOM_CAM_HW_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Section placement for large read-only tables (0 B in __PRELINK_TEXT & __DATA_CONST on Darwin kernel) ---- */
#if defined(__APPLE__) && (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE) || defined(XNU_TARGET_OS_OSX))
#define QCOM_CAM_RO_DATA __attribute__((section("__DATA,__firmware")))
#elif defined(__APPLE__)
#define QCOM_CAM_RO_DATA __attribute__((section("__DATA_CONST,__const")))
#else
#define QCOM_CAM_RO_DATA
#endif

/* ---- Physical base addresses and sizes (SM8550) ---- */
#define SM8550_CAM_PA_CMD_DB         0x81C60000ULL
#define SM8550_CAM_SZ_CMD_DB         0x00020000U
#define SM8550_CAM_PA_APPS_RSC       0x17A20000ULL
#define SM8550_CAM_SZ_APPS_RSC       0x00010000U
#define SM8550_CAM_PA_APPS_SMMU      0x15000000ULL
#define SM8550_CAM_SZ_APPS_SMMU      0x00100000U
#define SM8550_CAM_PA_GCC            0x00100000ULL
#define SM8550_CAM_SZ_GCC            0x00040000U
#define SM8550_CAM_PA_TLMM           0x0F100000ULL
#define SM8550_CAM_SZ_TLMM           0x00300000U
#define SM8550_CAM_PA_CAMCC          0x0ADE0000ULL
#define SM8550_CAM_SZ_CAMCC          0x00020000U

#define SM8550_CAM_PA_CCI0           0x0AC15000ULL
#define SM8550_CAM_PA_CCI1           0x0AC16000ULL
#define SM8550_CAM_PA_CCI2           0x0AC17000ULL
#define SM8550_CAM_SZ_CCI            0x00001000U

#define SM8550_CAM_PA_CPAS_TOP       0x0AC13000ULL
#define SM8550_CAM_SZ_CPAS_TOP       0x00001000U
#define SM8550_CAM_PA_CAMNOC         0x0AC19000ULL
#define SM8550_CAM_SZ_CAMNOC         0x0000A080U
#define SM8550_CAM_PA_CAM_RPMH       0x0BBF0000ULL
#define SM8550_CAM_SZ_CAM_RPMH       0x00001F00U

#define SM8550_CAM_PA_RT_CDM0        0x0AC25000ULL
#define SM8550_CAM_PA_RT_CDM1        0x0AC26000ULL
#define SM8550_CAM_PA_RT_CDM2        0x0AC27000ULL
#define SM8550_CAM_PA_RT_CDM3        0x0AC28000ULL
#define SM8550_CAM_PA_RT_CDM4        0x0AC29000ULL
#define SM8550_CAM_SZ_RT_CDM         0x00000400U

#define SM8550_CAM_PA_JPEG_ENC0      0x0AC2A000ULL
#define SM8550_CAM_PA_JPEG_DMA0      0x0AC2B000ULL
#define SM8550_CAM_SZ_JPEG           0x00001000U

#define SM8550_CAM_PA_BPS            0x0AC2C000ULL
#define SM8550_CAM_SZ_BPS            0x0000B000U
#define SM8550_CAM_PA_IPE0           0x0AC42000ULL
#define SM8550_CAM_SZ_IPE0           0x00018000U

#define SM8550_CAM_PA_SFE0           0x0AC9E000ULL
#define SM8550_CAM_PA_SFE1           0x0ACA6000ULL
#define SM8550_CAM_SZ_SFE            0x00008000U

#define SM8550_CAM_PA_ICP_CSR        0x0AC01000ULL
#define SM8550_CAM_SZ_ICP_CSR        0x00000400U
#define SM8550_CAM_PA_ICP_CIRQ       0x0AC01800ULL
#define SM8550_CAM_SZ_ICP_CIRQ       0x00000400U
#define SM8550_CAM_PA_ICP_WD0        0x0AC04000ULL
#define SM8550_CAM_SZ_ICP_WD0        0x00001000U

#define SM8550_CAM_PA_CSID_WRAPPER   0x0ACB6000ULL
#define SM8550_CAM_SZ_CSID_WRAPPER   0x00001000U
#define SM8550_CAM_PA_CSID0          0x0ACB7000ULL
#define SM8550_CAM_PA_CSID1          0x0ACB9000ULL
#define SM8550_CAM_PA_CSID2          0x0ACBB000ULL
#define SM8550_CAM_SZ_CSID           0x00000D00U
#define SM8550_CAM_PA_CSID_LITE0     0x0ACCA000ULL
#define SM8550_CAM_PA_CSID_LITE1     0x0ACCE000ULL
#define SM8550_CAM_SZ_CSID_LITE      0x00000A00U

#define SM8550_CAM_PA_VFE0           0x0AC62000ULL
#define SM8550_CAM_PA_VFE1           0x0AC71000ULL
#define SM8550_CAM_PA_VFE2           0x0AC80000ULL
#define SM8550_CAM_SZ_VFE            0x0000F000U
#define SM8550_CAM_PA_VFE_LITE0      0x0ACCB000ULL
#define SM8550_CAM_PA_VFE_LITE1      0x0ACCF000ULL
#define SM8550_CAM_SZ_VFE_LITE       0x00001800U

#define SM8550_CAM_PA_CSIPHY0        0x0ACE4000ULL
#define SM8550_CAM_PA_CSIPHY1        0x0ACE6000ULL
#define SM8550_CAM_PA_CSIPHY2        0x0ACE8000ULL
#define SM8550_CAM_PA_CSIPHY4        0x0ACEC000ULL
#define SM8550_CAM_SZ_CSIPHY         0x00002000U

/* ---- GIC SPI numbers (SM8550) ---- */
#define SM8550_CAM_SPI_CCI0          426U
#define SM8550_CAM_SPI_CCI1          427U
#define SM8550_CAM_SPI_CCI2          428U
#define SM8550_CAM_SPI_CPAS          459U
#define SM8550_CAM_SPI_ICP           463U
#define SM8550_CAM_SPI_RT_CDM0       456U
#define SM8550_CAM_SPI_RT_CDM1       663U
#define SM8550_CAM_SPI_RT_CDM2       701U
#define SM8550_CAM_SPI_RT_CDM3       348U
#define SM8550_CAM_SPI_RT_CDM4       349U
#define SM8550_CAM_SPI_JPEG_ENC0     372U
#define SM8550_CAM_SPI_JPEG_DMA0     475U
#define SM8550_CAM_SPI_SFE0          436U
#define SM8550_CAM_SPI_SFE1          433U
#define SM8550_CAM_SPI_CSID0         601U
#define SM8550_CAM_SPI_VFE0          602U
#define SM8550_CAM_SPI_CSID1         603U
#define SM8550_CAM_SPI_VFE1          604U
#define SM8550_CAM_SPI_CSID2         431U
#define SM8550_CAM_SPI_VFE2          688U
#define SM8550_CAM_SPI_CSID_LITE0    605U
#define SM8550_CAM_SPI_CSID_LITE1    376U
#define SM8550_CAM_SPI_VFE_LITE0     606U
#define SM8550_CAM_SPI_VFE_LITE1     377U
#define SM8550_CAM_SPI_CSIPHY0       477U
#define SM8550_CAM_SPI_CSIPHY1       478U
#define SM8550_CAM_SPI_CSIPHY2       479U
#define SM8550_CAM_SPI_CSIPHY4       122U

/* ---- RPMh BCM bandwidth votes ---- */
#define SM8550_CAM_BCM_VOTE_MASK         0x3FFFU /* BCM_TCS_CMD_VOTE_MASK; larger votes saturate */
#define SM8550_CAM_BCM_MM0_DISPLAY_FLOOR 0x0400U /* The display's share of MM0, added to every camera vote */
#define SM8550_CAM_BCM_MM1_ENABLE      0x0001U /* kalama.c bcm_mm1 enable_mask */

/* ---- CAMNOC bus width & SmartQoS constants (kalama-camera.dtsi + camera.ko) ---- */
#define SM8550_CAMNOC_BUS_WIDTH_BYTES      32ULL
#define SM8550_CAMNOC_BW_MARGIN_PERC       20ULL
#define SM8550_CAMNOC_AXI_MIN_IB_BW_BPS    3000000000ULL
#define SM8550_CAMNOC_NIU_COUNT            13U
#define SM8550_CAMNOC_SMART_QOS_RT_WR_CNT  4U
#define SM8550_CAMNOC_SMART_QOS_PRI_MIN    3U
#define SM8550_CAMNOC_SMART_QOS_PRI_MAX    6U

/* ---- CPAS TOP power-control offsets (0x0AC13000 + off, icp_hfi_spec.md) ---- */
#define SM8550_CPAS_TOP_IPE0_PWR_STATUS    0x003CU
#define SM8550_CPAS_TOP_IPE0_PWR_CTRL      0x0040U
#define SM8550_CPAS_TOP_BPS_PWR_STATUS     0x0044U
#define SM8550_CPAS_TOP_BPS_PWR_CTRL       0x0048U
#define SM8550_CPAS_TOP_QCHANNEL_CTRL      0x005CU /* camera.ko cam780_cpas100_qchannel_info */
#define SM8550_CPAS_TOP_QCHANNEL_STATUS    0x0060U /* bit 0: Q-channel power-on active */

/* CAMNOC SBM (Side-Band Manager) IRQ registers (camera.ko cam_cpas_v780_100_irq_sbm) */
#define SM8550_CAMNOC_SBM_ENABLE           0x0240U
#define SM8550_CAMNOC_SBM_STATUS           0x0248U
#define SM8550_CAMNOC_SBM_CLEAR            0x0280U

/* ---- APPS SMMU stream ID & mask ---- */
#define SM8550_CAM_SMMU_SID          0x0800U
#define SM8550_CAM_SMMU_MASK         0x0020U

/* ---- GCC Camera clock/reset offsets ---- */
#define SM8550_GCC_CAM_BCR           0x26000U
#define SM8550_GCC_CAM_AHB_CBCR      0x26004U
#define SM8550_GCC_CAM_NRT_AHB_CBCR  0x26008U
#define SM8550_GCC_CAM_RT_AHB_CBCR   0x2600CU
#define SM8550_GCC_CAM_HF_AXI_CBCR   0x26010U
#define SM8550_GCC_CAM_SF_AXI_CBCR   0x2601CU
#define SM8550_GCC_CAM_XO_CBCR       0x26028U

/* ---- CAM_CC register offsets (verified verbatim from Linux camcc-sm8550.c) ---- */
#define CAMCC_PLL0_BASE              0x00000U  /* Lucid OLE (1200 / 600 / 400 MHz) */
#define CAMCC_PLL1_BASE              0x01000U  /* Lucid OLE (IPE0 NPS/PPS: 455/575/675/825 MHz OUT_EVEN) */
#define CAMCC_PLL3_BASE              0x03000U  /* Lucid OLE (IFE0: 466/594/675/785 MHz OUT_EVEN) */
#define CAMCC_PLL4_BASE              0x04000U  /* Lucid OLE (IFE1: 466/594/675/785 MHz OUT_EVEN) */
#define CAMCC_PLL5_BASE              0x05000U  /* Lucid OLE (IFE2: 466/594/675/785 MHz OUT_EVEN) */
#define CAMCC_PLL6_BASE              0x06000U  /* Lucid OLE (SFE0: 466/594/675/785 MHz OUT_EVEN) */
#define CAMCC_PLL7_BASE              0x07000U  /* Lucid OLE (SFE1: 466/594/675/785 MHz OUT_EVEN) */
#define CAMCC_PLL8_BASE              0x08000U  /* Lucid OLE (BPS:  200/400/480/785 MHz OUT_EVEN) */
#define CAMCC_PLL9_BASE              0x09000U  /* Lucid OLE (ICP/JPEG/CRE: 480 MHz OUT_EVEN) */
#define CAMCC_BPS_BCR                0x10000U
#define CAMCC_BPS_GDSCR              0x10004U
#define CAMCC_FAST_AHB_RCGR          0x10018U
#define CAMCC_BPS_FAST_AHB_CBCR      0x10144U
#define CAMCC_SLOW_AHB_RCGR          0x10148U
#define CAMCC_BPS_AHB_CBCR           0x10274U
#define CAMCC_BPS_CLK_SRC            0x10278U
#define CAMCC_BPS_CBCR               0x103A4U
#define CAMCC_CPAS_BPS_CBCR          0x103B0U
#define CAMCC_IPE_0_BCR              0x103B4U
#define CAMCC_IPE_0_GDSCR            0x103B8U
#define CAMCC_IPE_NPS_CLK_SRC        0x103CCU
#define CAMCC_IPE_NPS_CBCR           0x104F8U
#define CAMCC_CPAS_IPE_NPS_CBCR      0x10504U
#define CAMCC_IPE_PPS_CBCR           0x10508U
#define CAMCC_IPE_NPS_AHB_CBCR       0x1051CU
#define CAMCC_IPE_NPS_FAST_AHB_CBCR  0x10520U
#define CAMCC_IPE_PPS_FAST_AHB_CBCR  0x10524U
#define CAMCC_IFE_0_BCR              0x11000U
#define CAMCC_IFE_0_GDSCR            0x11004U
#define CAMCC_IFE_0_CLK_SRC          0x11018U
#define CAMCC_IFE_0_CBCR             0x11144U
#define CAMCC_CPAS_IFE_0_CBCR        0x11150U
#define CAMCC_IFE_0_FAST_AHB_CBCR    0x1128CU
#define CAMCC_CPHY_RX_RCGR           0x11290U
#define CAMCC_IFE_1_BCR              0x12000U
#define CAMCC_IFE_1_GDSCR            0x12004U
#define CAMCC_IFE_1_CLK_SRC          0x12018U
#define CAMCC_IFE_1_CBCR             0x12144U
#define CAMCC_CPAS_IFE_1_CBCR        0x12150U
#define CAMCC_IFE_1_FAST_AHB_CBCR    0x1228CU
#define CAMCC_IFE_2_BCR              0x12290U
#define CAMCC_IFE_2_GDSCR            0x12294U
#define CAMCC_IFE_2_CLK_SRC          0x122A8U
#define CAMCC_IFE_2_CBCR             0x123D4U
#define CAMCC_CPAS_IFE_2_CBCR        0x123E0U
#define CAMCC_IFE_2_FAST_AHB_CBCR    0x1251CU
#define CAMCC_IFE_LITE_RCGR          0x13000U
#define CAMCC_IFE_LITE_CBCR          0x1312CU
#define CAMCC_CPAS_IFE_LITE_CBCR     0x13138U
#define CAMCC_IFE_LITE_CSID_RCGR     0x1313CU
#define CAMCC_IFE_LITE_CSID_CBCR     0x13268U
#define CAMCC_IFE_LITE_CPHY_RX_CBCR  0x13274U
#define CAMCC_IFE_LITE_AHB_CBCR      0x13278U
#define CAMCC_SFE_0_BCR              0x1327CU
#define CAMCC_SFE_0_GDSCR            0x13280U
#define CAMCC_SFE_0_CLK_SRC          0x13294U
#define CAMCC_SFE_0_CBCR             0x133C0U
#define CAMCC_CPAS_SFE_0_CBCR        0x133CCU
#define CAMCC_SFE_0_FAST_AHB_CBCR    0x133D8U
#define CAMCC_SFE_1_BCR              0x133DCU
#define CAMCC_SFE_1_GDSCR            0x133E0U
#define CAMCC_SFE_1_CLK_SRC          0x133F4U
#define CAMCC_SFE_1_CBCR             0x13520U
#define CAMCC_CPAS_SFE_1_CBCR        0x1352CU
#define CAMCC_SFE_1_FAST_AHB_CBCR    0x13538U
#define CAMCC_JPEG_CLK_SRC           0x13674U
#define CAMCC_JPEG_CBCR              0x137A0U
#define CAMCC_JPEG_1_CBCR            0x137ACU
#define CAMCC_ICP_BCR                0x137C0U
#define CAMCC_ICP_CLK_SRC            0x137C4U
#define CAMCC_ICP_CBCR               0x138F0U
#define CAMCC_ICP_AHB_CBCR           0x138FCU
#define CAMCC_CCI0_RCGR              0x13900U
#define CAMCC_CCI0_CBCR              0x13A2CU
#define CAMCC_CCI1_RCGR              0x13A30U
#define CAMCC_CCI1_CBCR              0x13B5CU
#define CAMCC_CCI2_RCGR              0x13B60U
#define CAMCC_CCI2_CBCR              0x13C8CU
#define CAMCC_CPAS_AHB_CBCR          0x13C90U
#define CAMCC_CPAS_FAST_AHB_CBCR     0x13C9CU
#define CAMCC_CSID_RCGR              0x13CA8U
#define CAMCC_CSID_CBCR              0x13DD4U
#define CAMCC_CAMNOC_AXI_RCGR        0x13DE0U
#define CAMCC_CAMNOC_AXI_CBCR        0x13F0CU
#define CAMCC_CAMNOC_DCD_XO_CBCR     0x13F18U
#define CAMCC_CAMNOC_XO_CBCR         0x13F1CU
#define CAMCC_QDSS_DEBUG_XO_CBCR     0x14054U
#define CAMCC_TITAN_TOP_GDSCR        0x14058U
#define CAMCC_CORE_AHB_CBCR          0x1406CU
#define CAMCC_XO_RCGR                0x14070U
#define CAMCC_GDSC_CLK_CBCR          0x1419CU
#define CAMCC_SLEEP_CLK_CBCR         0x142CCU
#define CAMCC_DRV_BCR                0x142D0U
#define CAMCC_DRV_XO_CBCR            0x142D4U
#define CAMCC_DRV_AHB_CBCR           0x142D8U
#define CAMCC_MCLK1_RCGR             0x15130U
#define CAMCC_MCLK1_CBCR             0x1525CU
#define CAMCC_MCLK2_RCGR             0x15260U
#define CAMCC_MCLK2_CBCR             0x1538CU
#define CAMCC_MCLK3_RCGR             0x15390U
#define CAMCC_MCLK3_CBCR             0x154BCU
#define CAMCC_MCLK4_RCGR             0x154C0U
#define CAMCC_MCLK4_CBCR             0x155ECU
#define CAMCC_CSI0PHYTIMER_RCGR      0x15980U
#define CAMCC_CSI0PHYTIMER_CBCR      0x15AACU
#define CAMCC_CSIPHY0_CBCR           0x15AB0U
#define CAMCC_CSID_CSIPHY_RX_CBCR    0x15AB4U
#define CAMCC_CSI1PHYTIMER_RCGR      0x15AB8U
#define CAMCC_CSI1PHYTIMER_CBCR      0x15BE4U
#define CAMCC_CSIPHY1_CBCR           0x15BE8U
#define CAMCC_CSI2PHYTIMER_RCGR      0x15BECU
#define CAMCC_CSI2PHYTIMER_CBCR      0x15D18U
#define CAMCC_CSIPHY2_CBCR           0x15D1CU
#define CAMCC_CSI4PHYTIMER_RCGR      0x15E54U
#define CAMCC_CSI4PHYTIMER_CBCR      0x15F80U
#define CAMCC_CSIPHY4_CBCR           0x15F84U

/* ---- Lucid OLE PLL0 register offsets ---- */
#define CAMCC_PLL_MODE               0x00U
#define CAMCC_PLL_OPMODE             0x04U
#define CAMCC_PLL_L_VAL              0x10U
#define CAMCC_PLL_ALPHA_VAL          0x14U
#define CAMCC_PLL_USER_CTL           0x18U
#define CAMCC_PLL_USER_CTL_U         0x1CU
#define CAMCC_PLL_CONFIG_CTL         0x20U
#define CAMCC_PLL_CONFIG_CTL_U       0x24U
#define CAMCC_PLL_CONFIG_CTL_U1      0x28U
#define CAMCC_PLL_TEST_CTL_U         0x30U
#define CAMCC_PLL_TEST_CTL_U1        0x34U
#define CAMCC_PLL_TEST_CTL_U2        0x38U

/* ---- TLMM GPIO assignments for Xiaomi 13 (fuxi) ---- */
#define FUXI_CAM_GPIO_MCLK1          101U  /* Rear Ultrawide OV13B10 MCLK (func 1, 6mA) */
#define FUXI_CAM_GPIO_MCLK2          102U  /* Rear Wide IMX800 MCLK (func 1, 4mA) */
#define FUXI_CAM_GPIO_MCLK3          103U  /* Rear Tele S5K3K1 MCLK (func 1, 6mA) */
#define FUXI_CAM_GPIO_MCLK4          104U  /* Front OV32C AON MCLK4 (func 1, 4mA, egpio!) */
#define FUXI_CAM_GPIO_CCI0_0_SDA     110U  /* CCI0 bus 0 SDA (OV13B10) */
#define FUXI_CAM_GPIO_CCI0_0_SCL     111U  /* CCI0 bus 0 SCL (OV13B10) */
#define FUXI_CAM_GPIO_CCI0_1_SDA     112U  /* CCI0 bus 1 SDA (IMX800) */
#define FUXI_CAM_GPIO_CCI0_1_SCL     113U  /* CCI0 bus 1 SCL (IMX800) */
#define FUXI_CAM_GPIO_CCI1_0_SDA     114U  /* CCI1 bus 0 SDA (S5K3K1) */
#define FUXI_CAM_GPIO_CCI1_0_SCL     115U  /* CCI1 bus 0 SCL (S5K3K1) */
#define FUXI_CAM_GPIO_CCI1_1_SDA     208U  /* CCI1 bus 1 AON SDA (OV32C, egpio!) */
#define FUXI_CAM_GPIO_CCI1_1_SCL     209U  /* CCI1 bus 1 AON SCL (OV32C, egpio!) */
#define FUXI_CAM_GPIO_RST_ULTRA      117U  /* Rear OV13B10 RESET_N */
#define FUXI_CAM_GPIO_RST_WIDE       118U  /* Rear IMX800 RESET_N */
#define FUXI_CAM_GPIO_RST_TELE       119U  /* Rear S5K3K1 RESET_N */
#define FUXI_CAM_GPIO_RST_FRONT      120U  /* Front OV32C RESET_N */
#define FUXI_CAM_GPIO_AVDD1_WIDE     69U   /* Rear IMX800 AVDD1 2.8V LDO EN */
#define FUXI_CAM_GPIO_AVDD2_WIDE     66U   /* Rear IMX800 AVDD2 1.8V LDO EN */
#define FUXI_CAM_GPIO_VANA_ULTRA     91U   /* Rear OV13B10 VANA 2.8V LDO EN */
#define FUXI_CAM_GPIO_VANA_TELE      57U   /* Rear S5K3K1 VANA 2.8V LDO EN */

/* ---- Platform abstraction for MMIO, delays, RPMh, SMMU, CCI, and HW locking ---- */
typedef struct QcomCamOps {
    void     *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t region, uint32_t off);
    void     (*wr32)(void *ctx, uint32_t region, uint32_t off, uint32_t val);
    void     (*udelay)(void *ctx, uint32_t us);
    void     (*msleep)(void *ctx, uint32_t ms);
    int      (*cmd_db_read)(void *ctx, uint8_t *buf, uint32_t len);
    int      (*rpmh_send)(void *ctx, uint32_t addr, uint32_t data);
    int      (*smmu_lock)(void *ctx);
    void     (*smmu_unlock)(void *ctx);
    void     (*cci_lock)(void *ctx, uint32_t cci_idx);
    void     (*cci_unlock)(void *ctx, uint32_t cci_idx);
    void     (*hw_lock)(void *ctx);
    void     (*hw_unlock)(void *ctx);
    uint64_t (*qtimer_ticks)(void *ctx); /* 19.2 MHz system counter, the clock of the CSID SOF latch */
} QcomCamOps;

/* Bandwidth of one CPAS port (QCOM_CAM_BW_*) in bytes per second through the kernel's interconnect framework, set by the
 * kernel glue. Without it, or when it answers QCOM_CAM_BW_DIRECT, the bus clock managers are written here. */
extern int (*qcom_cam_set_bw)(uint32_t port, uint64_t ab, uint64_t ib);

enum { QCOM_CAM_BW_HF = 0, QCOM_CAM_BW_SF = 1, QCOM_CAM_BW_ICP = 2 };
#define QCOM_CAM_BW_DIRECT 1

enum QcomCamRegion {
    QCOM_CAM_REG_APPS_RSC     = 0,
    QCOM_CAM_REG_GCC          = 1,
    QCOM_CAM_REG_TLMM         = 2,
    QCOM_CAM_REG_CAMCC        = 3,
    QCOM_CAM_REG_CCI0         = 4,
    QCOM_CAM_REG_CCI1         = 5,
    QCOM_CAM_REG_CSIPHY0      = 6,
    QCOM_CAM_REG_CSIPHY1      = 7,
    QCOM_CAM_REG_CSIPHY2      = 8,
    QCOM_CAM_REG_CSIPHY4      = 9,
    QCOM_CAM_REG_CSID_LITE0   = 10,
    QCOM_CAM_REG_CSID_LITE1   = 11,
    QCOM_CAM_REG_VFE_LITE0    = 12,
    QCOM_CAM_REG_VFE_LITE1    = 13,
    QCOM_CAM_REG_APPS_SMMU    = 14,
    QCOM_CAM_REG_CSID_WRAPPER = 15,
    QCOM_CAM_REG_CSID0        = 16,
    QCOM_CAM_REG_CSID1        = 17,
    QCOM_CAM_REG_VFE0         = 18,
    QCOM_CAM_REG_VFE1         = 19,
    QCOM_CAM_REG_CSID2        = 20,
    QCOM_CAM_REG_VFE2         = 21,
    QCOM_CAM_REG_SFE0         = 22,
    QCOM_CAM_REG_SFE1         = 23,
    QCOM_CAM_REG_CPAS_TOP     = 24,
    QCOM_CAM_REG_CAMNOC       = 25,
    QCOM_CAM_REG_RT_CDM0      = 26,
    QCOM_CAM_REG_RT_CDM1      = 27,
    QCOM_CAM_REG_RT_CDM2      = 28,
    QCOM_CAM_REG_RT_CDM3      = 29,
    QCOM_CAM_REG_RT_CDM4      = 30,
    QCOM_CAM_REG_BPS          = 31,
    QCOM_CAM_REG_IPE0         = 32,
    QCOM_CAM_REG_ICP_CSR      = 33,
    QCOM_CAM_REG_ICP_CIRQ     = 34,
    QCOM_CAM_REG_ICP_WD0      = 35,
    QCOM_CAM_REG_JPEG_ENC0    = 36,
    QCOM_CAM_REG_JPEG_DMA0    = 37,
    QCOM_CAM_REG_CCI2         = 38,
    QCOM_CAM_REG_COUNT        = 39
};

/* ---- SM8550 CAM_CC voltage/frequency corners (kalama-camera.dtsi) ---- */
typedef enum QcomCamClkCorner {
    QCOM_CAM_CLK_LOWSVS  = 0,
    QCOM_CAM_CLK_SVS     = 1,
    QCOM_CAM_CLK_SVS_L1  = 2,
    QCOM_CAM_CLK_NOMINAL = 3,
    QCOM_CAM_CLK_TURBO   = 4,
    QCOM_CAM_CLK_CORNER_COUNT = 5
} QcomCamClkCorner;

/* ---- CAMNOC SmartQoS state (4 real-time write NIUs) ---- */
typedef struct QcomCamCamnocQosState {
    uint32_t rt_wr_lut_applied[SM8550_CAMNOC_SMART_QOS_RT_WR_CNT];
    uint8_t  initialized;
    uint8_t  pad[3];
} QcomCamCamnocQosState;

/* ---- RPMh regulator table & cross-subsystem rail safety flags ---- */
#define QCOM_CAM_RAIL_COUNT          17U
#define QCOM_CAM_RAIL_FLAG_NONE      0U
#define QCOM_CAM_RAIL_FLAG_SHARED    (1U << 0) /* Shared across multiple camera sensors */
#define QCOM_CAM_RAIL_FLAG_NEVER_OFF (1U << 1) /* Cross-subsystem shared rails (L14B touch, BOB1 audio, S4G/S6G Wi-Fi/BT, L1E/L3E UFS/PCIe0/USB): NEVER turn off! */

typedef struct QcomCamRailSpec {
    const char *name;
    uint32_t    mv;
    uint32_t    mode;
    uint32_t    flags;
    uint32_t    sensor_mask;
} QcomCamRailSpec;

/* ---- CMD-DB lookup result ---- */
typedef struct QcomCamRpmhRes {
    uint32_t addr;
    uint16_t levels[16];
    uint32_t level_cnt;
    uint32_t bcm_unit;             /* struct bcm_db: unit, width */
    uint32_t bcm_width;
} QcomCamRpmhRes;

/* ---- Hardware bring-up status snapshot ---- */
typedef struct QcomCamBringupState {
    uint32_t rpmh_mask;
    uint32_t rpmh_mask_hi;
    uint32_t mmcx_vlvl;
    uint32_t mxc_vlvl;
    uint32_t gcc_bcr;
    uint32_t gcc_ahb;
    uint32_t gcc_xo;
    uint32_t gcc_hf_axi;
    uint32_t titan_gdscr;
    uint32_t titan_cfg;
    uint32_t pll0_mode;
    uint32_t pll3_mode;
    uint32_t pll4_mode;
    uint32_t pll5_mode;
    uint32_t ife0_gdscr;
    uint32_t ife1_gdscr;
    uint32_t ife2_gdscr;
    uint32_t ife0_cbcr;
    uint32_t ife1_cbcr;
    uint32_t ife2_cbcr;
    uint32_t cpas_ahb;
    uint32_t core_ahb_rb;
    uint32_t camnoc_axi;
    uint32_t cci0_cbcr;
    uint32_t cci1_cbcr;
    uint32_t mclk1_cbcr;
    uint32_t mclk2_cbcr;
    uint32_t mclk3_cbcr;
    uint32_t mclk4_cbcr;
    uint32_t csid_cbcr;
    uint32_t ife_lite_cbcr;
    uint32_t csiphy0_cbcr;
    uint32_t csiphy1_cbcr;
    uint32_t csiphy2_cbcr;
    uint32_t csiphy4_cbcr;
    uint32_t cci_clk_37m5;
    uint32_t gpio208_ctl;
    uint32_t gpio209_ctl;
    uint32_t smmu_cb;
    uint32_t mm0_bcm_vote;
    uint32_t mm1_bcm_vote;
    uint32_t mm0_bcm_addr;
    uint32_t mm1_bcm_addr;
    uint32_t mm0_bcm_unit;
    uint32_t mm0_bcm_width;
    uint32_t rail_addr[QCOM_CAM_RAIL_COUNT];
    int32_t  error;
} QcomCamBringupState;

/* ---- Reference-counted multi-camera shared power/clock/GDSC/bus state ---- */
typedef struct QcomCamPowerState {
    uint32_t sensor_ref[4];        /* Per-sensor active refcount (0=Wide, 1=Front, 2=Ultra, 3=Tele) */
    uint32_t active_sensor_mask;   /* Bitmask of currently powered sensors */
    uint32_t ref_titan_top_gdsc;   /* Shared across all 4 streams (never collapsed) */
    uint32_t ref_ife_gdsc[3];      /* [0]=IFE0, [1]=IFE1, [2]=IFE2 */
    uint32_t ref_ife_lite_clks;    /* Shared by active IFE_LITE routes (LITE0/LITE1) */
    uint32_t ref_csid_clks;        /* Shared by ALL active Full CSID0/1/2 routes */
    uint32_t ref_csiphy_ldoe;      /* L1E / L3E shared across all 4 CSIPHYs */
    uint32_t ref_rear_vio_l2c;     /* L2C (1.8V) shared by Wide + Ultra + Tele */
    uint32_t ref_rear_bob2;        /* BOB2 (3.104V) shared by Wide + Ultra + Tele */
    uint32_t ref_smmu;             /* Shared APPS SMMU bypass state */
    uint32_t ref_cci_active[2];    /* Active master count on CCI0 / CCI1 */
    uint32_t rail_addr[QCOM_CAM_RAIL_COUNT];
    uint32_t rail_on;              /* Bit per rail: all requests of the last enable were answered */
    uint32_t mm0_bcm_addr;
    uint32_t mm1_bcm_addr;
    uint32_t mm0_bcm_unit;
    uint32_t mm0_bcm_width;
    uint32_t mm0_bcm_vote;         /* Peak field of the last MM0 vote */
    uint32_t mm1_bcm_vote;
    uint32_t hf_kbps;              /* CAMNOC HF bandwidth of all streams, ab = ib */
    uint32_t never_off_blocked;    /* Guard counter incremented on any attempt to disable L14B/BOB1 */
    uint32_t tcs_idx;
    uint8_t  imx800_sram_valid;    /* 1 while IMX800 RST_WIDE stayed HIGH (LRC/QSC retained in SRAM) */
    uint8_t  static_ife_mask;      /* Bitmask of sensors that acquired static IFE/CSID refs via sensor_power_get */
    uint8_t  pad[2];
} QcomCamPowerState;

int      qcom_cam_cmd_db_find(const uint8_t *db, uint32_t sz, const char *name, QcomCamRpmhRes *out);
uint32_t qcom_cam_arc_hlvl(const QcomCamRpmhRes *res, uint16_t min_vlvl);
int      qcom_cam_rpmh_send_tcs(const QcomCamOps *ops, uint32_t tcs_idx, uint32_t addr, uint32_t data);

const QcomCamRailSpec *qcom_cam_hw_rail_specs(uint32_t *out_count);
int      qcom_cam_hw_rail_can_disable(const char *name);
int      qcom_cam_hw_rail_set_enable(const QcomCamOps *ops, QcomCamPowerState *ps,
                                     const char *name, int enable);
int      qcom_cam_hw_vote_hf_bandwidth(const QcomCamOps *ops, QcomCamPowerState *ps, uint32_t hf_kbps);
int      qcom_cam_hw_vote_sf_bandwidth(uint32_t sf_kbps);
int      qcom_cam_hw_region_info(uint32_t region, uint64_t *out_pa, uint32_t *out_sz);

int      qcom_cam_vote_rails(const QcomCamOps *ops, const uint8_t *cmd_db, uint32_t db_sz,
                             uint32_t tcs_idx, QcomCamBringupState *st);
uint32_t qcom_cam_enable_cbcr_hwcg(const QcomCamOps *ops, uint32_t region, uint32_t off);
uint32_t qcom_cam_enable_cbcr(const QcomCamOps *ops, uint32_t region, uint32_t off);
void     qcom_cam_disable_cbcr(const QcomCamOps *ops, uint32_t region, uint32_t off);
void     qcom_cam_rcg2_set(const QcomCamOps *ops, uint32_t cmd_off, uint32_t src,
                           uint32_t hid, uint32_t m, uint32_t n);
uint32_t qcom_cam_enable_pll0_lucid_ole(const QcomCamOps *ops);
uint32_t qcom_cam_program_lucid_ole_pll(const QcomCamOps *ops, uint32_t pll_base,
                                        uint32_t l_val, uint32_t alpha_val, int force_reconfig);
void     qcom_cam_disable_lucid_ole_pll(const QcomCamOps *ops, uint32_t pll_base);
uint32_t qcom_cam_enable_ife_pll_lucid_ole(const QcomCamOps *ops, uint32_t pll_base);
int      qcom_cam_hw_set_ife_rate(const QcomCamOps *ops, uint32_t ife_idx,
                                  QcomCamClkCorner corner, uint32_t *out_mhz);
int      qcom_cam_hw_set_bus_clocks(const QcomCamOps *ops, QcomCamClkCorner corner);
QcomCamClkCorner qcom_cam_hw_select_camnoc_corner(uint64_t peak_niu_bw_bps, uint64_t *out_req_hz);
int      qcom_cam_hw_enable_ife(const QcomCamOps *ops, uint32_t ife_idx,
                                uint32_t *out_pll_mode, uint32_t *out_gdscr, uint32_t *out_cbcr);
int      qcom_cam_hw_enable_ife_at_corner(const QcomCamOps *ops, uint32_t ife_idx,
                                          QcomCamClkCorner corner, uint32_t *out_pll_mode,
                                          uint32_t *out_gdscr, uint32_t *out_cbcr);
void     qcom_cam_hw_disable_ife(const QcomCamOps *ops, uint32_t ife_idx);
int      qcom_cam_hw_enable_ipe0(const QcomCamOps *ops, QcomCamClkCorner corner,
                                 uint32_t *out_gdscr, uint32_t *out_mhz);
void     qcom_cam_hw_disable_ipe0(const QcomCamOps *ops);
int      qcom_cam_hw_enable_bps(const QcomCamOps *ops, QcomCamClkCorner corner,
                                uint32_t *out_gdscr, uint32_t *out_mhz);
void     qcom_cam_hw_disable_bps(const QcomCamOps *ops);
int      qcom_cam_hw_enable_icp(const QcomCamOps *ops, QcomCamClkCorner corner, uint32_t *out_mhz);
void     qcom_cam_hw_disable_icp(const QcomCamOps *ops);
int      qcom_cam_hw_enable_sfe(const QcomCamOps *ops, uint32_t sfe_idx,
                                QcomCamClkCorner corner, uint32_t *out_gdscr, uint32_t *out_mhz);
void     qcom_cam_hw_disable_sfe(const QcomCamOps *ops, uint32_t sfe_idx);
/* Core bitmask for qcom_cam_hw_set_gdsc_hw_mode() — matches QCOM_CAM_HFI_PC_CORE_{BPS0,IPE0}. */
#define QCOM_CAM_HW_GDSC_CORE_BPS0   0x00000001U
#define QCOM_CAM_HW_GDSC_CORE_IPE0   0x00010000U

int      qcom_cam_hw_set_gdsc_hw_mode(const QcomCamOps *ops, uint32_t core_mask, int hw_mode);

/* ---- CAMNOC 13-NIU QoS & Dynamic SmartQoS (camera.ko cam_cpas_v780_100_camnoc_specific) ---- */
int      qcom_cam_cpas_qchannel_handshake(const QcomCamOps *ops, int power_on, int force_on);
int      qcom_cam_camnoc_init_qos(const QcomCamOps *ops, QcomCamCamnocQosState *state);
int      qcom_cam_camnoc_update_smart_qos(const QcomCamOps *ops, QcomCamCamnocQosState *state,
                                          const uint64_t bw_bps[SM8550_CAMNOC_SMART_QOS_RT_WR_CNT],
                                          uint32_t out_luts[SM8550_CAMNOC_SMART_QOS_RT_WR_CNT]);
void     qcom_cam_tlmm_cfg(const QcomCamOps *ops, uint32_t gpio, uint32_t func, uint32_t drv_ma,
                           uint32_t pull, int is_out, int out_val, int i2c_pull);

int      qcom_cam_hw_power_up(const QcomCamOps *ops, const uint8_t *cmd_db, uint32_t db_sz,
                              uint32_t tcs_idx, QcomCamBringupState *st);
void     qcom_cam_hw_power_state_init(QcomCamPowerState *ps, const QcomCamBringupState *st, uint32_t tcs_idx);
int      qcom_cam_hw_sensor_power_get_ex(const QcomCamOps *ops, QcomCamPowerState *ps,
                                         uint32_t sensor_id, int manage_ife_clks);
void     qcom_cam_hw_sensor_power_put_ex(const QcomCamOps *ops, QcomCamPowerState *ps,
                                         uint32_t sensor_id, int manage_ife_clks);
int      qcom_cam_hw_sensor_power_get(const QcomCamOps *ops, QcomCamPowerState *ps, uint32_t sensor_id);
void     qcom_cam_hw_sensor_power_put(const QcomCamOps *ops, QcomCamPowerState *ps, uint32_t sensor_id);
int      qcom_cam_hw_ife_route_power_get(const QcomCamOps *ops, QcomCamPowerState *ps,
                                         int is_lite, uint32_t primary_ife_idx,
                                         int is_dual_ife, uint32_t secondary_ife_idx,
                                         QcomCamClkCorner corner);
void     qcom_cam_hw_ife_route_power_put(const QcomCamOps *ops, QcomCamPowerState *ps,
                                         int is_lite, uint32_t primary_ife_idx,
                                         int is_dual_ife, uint32_t secondary_ife_idx);
void     qcom_cam_hw_power_down_safe(const QcomCamOps *ops);
void     qcom_cam_hw_wake_sensors(const QcomCamOps *ops);
void     qcom_cam_hw_idle_collapse(const QcomCamOps *ops, QcomCamPowerState *ps);
int      qcom_cam_hw_idle_resume(const QcomCamOps *ops, QcomCamPowerState *ps);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAM_HW_H */

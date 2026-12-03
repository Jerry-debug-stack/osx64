#ifndef OS_AHCI_H
#define OS_AHCI_H
#include <stdint.h>
#include <stddef.h>
#define AHCI_PRDT_ENTRIES 8
#define AHCI_PRDT_BYTES (AHCI_PRDT_ENTRIES * 4096U)
typedef enum {
    FIS_TYPE_REG_H2D = 0x27,   // Register FIS - host to device
    FIS_TYPE_REG_D2H = 0x34,   // Register FIS - device to host
    FIS_TYPE_DMA_ACT = 0x39,   // DMA activate FIS - device to host
    FIS_TYPE_DMA_SETUP = 0x41, // DMA setup FIS - bidirectional
    FIS_TYPE_DATA = 0x46,      // Data FIS - bidirectional
    FIS_TYPE_BIST = 0x58,      // BIST activate FIS - bidirectional
    FIS_TYPE_PIO_SETUP = 0x5F, // PIO setup FIS - device to host
    FIS_TYPE_DEV_BITS = 0xA1,  // Set device bits FIS - device to host
} fis_type_t;

typedef struct {
    // DWORD 0
    uint8_t fis_type;   // FIS_TYPE_REG_H2D
    uint8_t pmport : 4; // Port multiplier
    uint8_t rsv0 : 3;   // Reserved
    uint8_t c : 1;      // 1: Command, 0: Control
    uint8_t command;    // Command register
    uint8_t featurel;   // Feature register, 7:0
    // DWORD 1
    uint8_t lba0;   // LBA low register, 7:0
    uint8_t lba1;   // LBA mid register, 15:8
    uint8_t lba2;   // LBA high register, 23:16
    uint8_t device; // Device register
    // DWORD 2
    uint8_t lba3;     // LBA register, 31:24
    uint8_t lba4;     // LBA register, 39:32
    uint8_t lba5;     // LBA register, 47:40
    uint8_t featureh; // Feature register, 15:8
    // DWORD 3
    uint8_t countl;  // Count register, 7:0
    uint8_t counth;  // Count register, 15:8
    uint8_t icc;     // Isochronous command completion
    uint8_t control; // Control register
    // DWORD 4
    uint8_t rsv1[4]; // Reserved
} __attribute__((packed)) fis_reg_h2d_t;

typedef struct {
    // DWORD 0
    uint8_t fis_type;   // FIS_TYPE_REG_D2H
    uint8_t pmport : 4; // Port multiplier
    uint8_t rsv0 : 2;   // Reserved
    uint8_t i : 1;      // Interrupt bit
    uint8_t rsv1 : 1;   // Reserved
    uint8_t status;     // Status register
    uint8_t error;      // Error register
    // DWORD 1
    uint8_t lba0;   // LBA low register, 7:0
    uint8_t lba1;   // LBA mid register, 15:8
    uint8_t lba2;   // LBA high register, 23:16
    uint8_t device; // Device register
    // DWORD 2
    uint8_t lba3; // LBA register, 31:24
    uint8_t lba4; // LBA register, 39:32
    uint8_t lba5; // LBA register, 47:40
    uint8_t rsv2; // Reserved
    // DWORD 3
    uint8_t countl;  // Count register, 7:0
    uint8_t counth;  // Count register, 15:8
    uint8_t rsv3[2]; // Reserved
    // DWORD 4
    uint8_t rsv4[4]; // Reserved
} __attribute__((packed)) fis_reg_d2h_t;

typedef struct {
    // DWORD 0
    uint8_t fis_type;   // FIS_TYPE_DATA
    uint8_t pmport : 4; // Port multiplier
    uint8_t rsv0 : 4;   // Reserved
    uint8_t rsv1[2];    // Reserved
    // DWORD 1 ~ N
    uint32_t data[]; // Payload
} __attribute__((packed)) fis_data_t;

typedef struct {
    // DWORD 0
    uint8_t fis_type;   // FIS_TYPE_PIO_SETUP
    uint8_t pmport : 4; // Port multiplier
    uint8_t rsv0 : 1;   // Reserved
    uint8_t d : 1;      // Data transfer direction, 1 - device to host
    uint8_t i : 1;      // Interrupt bit
    uint8_t rsv1 : 1;
    uint8_t status; // Status register
    uint8_t error;  // Error register
    // DWORD 1
    uint8_t lba0;   // LBA low register, 7:0
    uint8_t lba1;   // LBA mid register, 15:8
    uint8_t lba2;   // LBA high register, 23:16
    uint8_t device; // Device register
    // DWORD 2
    uint8_t lba3; // LBA register, 31:24
    uint8_t lba4; // LBA register, 39:32
    uint8_t lba5; // LBA register, 47:40
    uint8_t rsv2; // Reserved
    // DWORD 3
    uint8_t countl;   // Count register, 7:0
    uint8_t counth;   // Count register, 15:8
    uint8_t rsv3;     // Reserved
    uint8_t e_status; // New value of status register
    // DWORD 4
    uint16_t tc;     // Transfer count
    uint8_t rsv4[2]; // Reserved
} __attribute__((packed)) fis_pio_setup_t;

typedef struct {
    // DWORD 0
    uint8_t fis_type;     // FIS_TYPE_DMA_SETUP
    uint8_t pmport : 4;   // Port multiplier
    uint8_t rsv0 : 1;     // Reserved
    uint8_t d : 1;        // Data transfer direction, 1 - device to host
    uint8_t i : 1;        // Interrupt bit
    uint8_t a : 1;        // Auto-activate. Specifies if DMA Activate FIS is needed
    uint8_t rsved[2];     // Reserved
                          // DWORD 1&2
    uint64_t DMAbufferID; // DMA Buffer Identifier. Used to Identify DMA buffer in host memory.
    // SATA Spec says host specific and not in Spec. Trying AHCI spec might work.
    // DWORD 3
    uint32_t rsvd; // More reserved
    // DWORD 4
    uint32_t DMAbufOffset; // Byte offset into buffer. First 2 bits must be 0
    // DWORD 5
    uint32_t TransferCount; // Number of bytes to transfer. Bit 0 must be 0
    // DWORD 6
    uint32_t resvd; // Reserved
} __attribute__((packed)) fis_dma_setup_t;

typedef volatile struct {
    uint32_t clb;       // 0x00, command list base address, 1K-byte aligned
    uint32_t clbu;      // 0x04, command list base address upper 32 bits
    uint32_t fb;        // 0x08, FIS base address, 256-byte aligned
    uint32_t fbu;       // 0x0C, FIS base address upper 32 bits
    uint32_t is;        // 0x10, interrupt status
    uint32_t ie;        // 0x14, interrupt enable
    uint32_t cmd;       // 0x18, command and status
    uint32_t rsv0;      // 0x1C, Reserved
    uint32_t tfd;       // 0x20, task file data
    uint32_t sig;       // 0x24, signature
    uint32_t ssts;      // 0x28, SATA status (SCR0:SStatus)
    uint32_t sctl;      // 0x2C, SATA control (SCR2:SControl)
    uint32_t serr;      // 0x30, SATA error (SCR1:SError)
    uint32_t sact;      // 0x34, SATA active (SCR3:SActive)
    uint32_t ci;        // 0x38, command issue
    uint32_t sntf;      // 0x3C, SATA notification (SCR4:SNotification)
    uint32_t fbs;       // 0x40, FIS-based switch control
    uint32_t rsv1[11];  // 0x44 ~ 0x6F, Reserved
    uint32_t vendor[4]; // 0x70 ~ 0x7F, vendor specific
} __attribute__((packed)) hba_port_t;

typedef volatile struct {
    // 0x00 - 0x2B, Generic Host Control
    uint32_t cap;     // 0x00, Host capability
    uint32_t ghc;     // 0x04, Global host control
    uint32_t is;      // 0x08, Interrupt status
    uint32_t pi;      // 0x0C, Port implemented
    uint32_t vs;      // 0x10, Version
    uint32_t ccc_ctl; // 0x14, Command completion coalescing control
    uint32_t ccc_pts; // 0x18, Command completion coalescing ports
    uint32_t em_loc;  // 0x1C, Enclosure management location
    uint32_t em_ctl;  // 0x20, Enclosure management control
    uint32_t cap2;    // 0x24, Host capabilities extended
    uint32_t bohc;    // 0x28, BIOS/OS handoff control and status
    // 0x2C - 0x9F, Reserved
    uint8_t rsv[0xA0 - 0x2C];
    // 0xA0  - 0xFF, Vendor specific registers
    uint8_t vendor[0x100 - 0xA0];
    // 0x100 - 0x10FF, Port control registers
    hba_port_t ports[32]; // 1 ~ 32
} __attribute__((packed)) hba_mem_t;

typedef volatile struct {
    // 0x00
    fis_dma_setup_t dsfis; // DMA Setup FIS
    uint8_t pad0[4];
    // 0x20
    fis_pio_setup_t psfis; // PIO Setup FIS
    uint8_t pad1[12];
    // 0x40
    fis_reg_d2h_t rfis; // Register – Device to Host FIS
    uint8_t pad2[4];
    // 0x58
    uint8_t sdbfis[8];
    // FIS_DEV_BITS	sdbfis;		// Set Device Bit FIS
    //  0x60
    uint8_t ufis[64];
    // 0xA0
    uint8_t rsv[0x100 - 0xA0];
} __attribute__((packed)) hba_fis_t;

typedef struct {
    // DW0
    uint8_t cfl : 5;  // Command FIS length in DWORDS, 2 ~ 16
    uint8_t a : 1;    // ATAPI
    uint8_t w : 1;    // Write, 1: H2D, 0: D2H
    uint8_t p : 1;    // Prefetchable
    uint8_t r : 1;    // Reset
    uint8_t b : 1;    // BIST
    uint8_t c : 1;    // Clear busy upon R_OK
    uint8_t rsv0 : 1; // Reserved
    uint8_t pmp : 4;  // Port multiplier port
    uint16_t prdtl;   // Physical region descriptor table length in entries
    // DW1
    volatile uint32_t prdbc; // Physical region descriptor byte count transferred
    // DW2, 3
    uint32_t ctba;  // Command table descriptor base address
    uint32_t ctbau; // Command table descriptor base address upper 32 bits
    // DW4 - 7
    uint32_t rsv1[4]; // Reserved
} __attribute__((packed)) hba_cmd_header_t;

typedef struct {
    uint32_t dba;  // Data base address
    uint32_t dbau; // Data base address upper 32 bits
    uint32_t rsv0; // Reserved
    // DW3
    uint32_t dbc : 22; // Byte count, 4M max
    uint32_t rsv1 : 9; // Reserved
    uint32_t i : 1;    // Interrupt on completion
} __attribute__((packed)) hba_prdt_entry_t;

typedef struct {
    // 0x00
    uint8_t cfis[64]; // Command FIS
    // 0x40
    uint8_t acmd[16]; // ATAPI command, 12 or 16 bytes
    // 0x50
    uint8_t rsv[48]; // Reserved
    // 0x80
    hba_prdt_entry_t prdt_entry[8]; // Physical region descriptor table entries, 0 ~ 65535
} __attribute__((packed)) hba_cmd_tbl_t;

typedef struct {
    /* Word 0: General Configuration */
    uint16_t general_config;

    /* Word 1: Obsolete */
    uint16_t obsolete_1;

    /* Word 2: Specific Configuration */
    uint16_t specific_config;

    /* Word 3-5: Obsolete CHS parameters */
    uint16_t obsolete_chs[3];

    /* Word 6: Obsolete */
    uint16_t obsolete_2;

    /* Word 7-8: Obsolete */
    uint16_t obsolete_3[2];

    /* Word 9: Obsolete */
    uint16_t obsolete_4;

    /* Word 10-19: Serial Number (20 ASCII characters) */
    uint8_t serial_number[20];

    /* Word 20-21: Obsolete */
    uint16_t obsolete_5[2];

    /* Word 22: Obsolete */
    uint16_t obsolete_6;

    /* Word 23-26: Firmware Revision (8 ASCII characters) */
    uint8_t firmware_revision[8];

    /* Word 27-46: Model Number (40 ASCII characters) */
    uint8_t model_number[40];

    /* Word 47: Read/Write Multiple Support */
    uint16_t read_write_multiple;

    /* Word 48: Trusted Computing Feature Set */
    uint16_t trusted_computing;

    /* Word 49: Capabilities */
    uint16_t capabilities;

    /* Word 50: Capabilities */
    uint16_t capabilities2;

    /* Word 51: PIO Transfer Modes */
    uint16_t pio_modes;

    /* Word 52: DMA Transfer Modes */
    uint16_t dma_modes;

    /* Word 53-59: Various fields */
    uint16_t field_53;
    uint16_t field_54;
    uint16_t field_55;
    uint16_t field_56;
    uint16_t field_57;
    uint16_t field_58;
    uint16_t field_59;

    /* Word 60-61: Total User Addressable Sectors (LBA28) */
    uint32_t lba_sectors_28;

    /* Word 62: Multiword DMA Settings */
    uint16_t dma_settings;

    /* Word 63-99: Various fields */
    uint16_t reserved_1[37];

    /* Word 100-103: Total User Addressable Sectors (LBA48) */
    uint64_t lba_sectors_48;

    /* Word 104-105: Various fields */
    uint16_t reserved_104_105[2];

    /* Word 106: validity, logical and physical sector size flags */
    uint16_t sector_size_info;

    /* Word 107-116: Various fields */
    uint16_t reserved_107_116[10];

    /* Word 117-118: Logical sector size in 16-bit words, if word 106 bit 12 */
    uint32_t logical_sector_words;

    /* Word 119-127: Various fields */
    uint16_t reserved_119_127[9];

    /* Word 128-159: Security features */
    uint16_t security[32];

    /* Word 160-255: Vendor specific and other data */
    uint16_t vendor_specific[96];
} __attribute__((packed)) ahci_identify_t;

/* SATA FIS, AHCI MMIO and DMA descriptors are hardware-defined layouts. */
_Static_assert(sizeof(fis_reg_h2d_t) == 20, "H2D register FIS layout");
_Static_assert(sizeof(fis_reg_d2h_t) == 20, "D2H register FIS layout");
_Static_assert(sizeof(fis_data_t) == 4, "data FIS header layout");
_Static_assert(sizeof(fis_pio_setup_t) == 20, "PIO setup FIS layout");
_Static_assert(sizeof(fis_dma_setup_t) == 28, "DMA setup FIS layout");
_Static_assert(sizeof(hba_port_t) == 0x80, "AHCI port register layout");
_Static_assert(offsetof(hba_mem_t, ports) == 0x100, "AHCI port register offset");
_Static_assert(sizeof(hba_mem_t) == 0x1100, "AHCI controller register layout");
_Static_assert(sizeof(hba_fis_t) == 0x100, "AHCI receive FIS layout");
_Static_assert(sizeof(hba_cmd_header_t) == 32, "AHCI command header layout");
_Static_assert(sizeof(hba_prdt_entry_t) == 16, "AHCI PRDT entry layout");
_Static_assert(offsetof(hba_cmd_tbl_t, prdt_entry) == 0x80, "AHCI PRDT offset");
_Static_assert(sizeof(hba_cmd_tbl_t) == 0x100, "AHCI command table layout");
_Static_assert(sizeof(ahci_identify_t) == 512, "ATA IDENTIFY layout");

#define SATA_SIG_ATA 0x00000101   // SATA drive
#define SATA_SIG_ATAPI 0xEB140101 // SATAPI drive
#define SATA_SIG_SEMB 0xC33C0101  // Enclosure management bridge
#define SATA_SIG_PM 0x96690101    // Port multiplier

#define AHCI_DEV_NULL 0
#define AHCI_DEV_SATA 1
#define AHCI_DEV_SEMB 2
#define AHCI_DEV_PM 3
#define AHCI_DEV_SATAPI 4

#define ATA_DEV_BUSY 0x80
#define ATA_DEV_DRQ 0x08
#define ATA_DEV_ERR 0x01

#define HBA_PxIS_TFES (1U << 30)
#define HBA_PxIS_HBFS (1U << 29)
#define HBA_PxIS_HBDS (1U << 28)
#define HBA_PxIS_IFS (1U << 27)

#define HBA_PORT_IPM_ACTIVE 1
#define HBA_PORT_DET_PRESENT 3

#define HBA_PxCMD_ST 0x0001
#define HBA_PxCMD_FRE 0x0010
#define HBA_PxCMD_FR 0x4000
#define HBA_PxCMD_CR 0x8000

#define AHCI_OPERATION_HANDLING 0x0
#define AHCI_OPERATION_END_SUCCESS 0x1
#define AHCI_OPERATION_END_FAILED 0x2
#define AHCI_OPERATION_WAITING 0x3

#define AHCI_DISK_FREE 0x0
#define AHCI_DISK_IN_PROGRESS 0x1

#define AHCI_MAX_DEVICES 32

#include "task.h"
#include "lib/safelist.h"
#include "lib/irq_event.h"

typedef struct ahci_request {
    /* Command and caller-owned result. */
    uint64_t lba;
    uint32_t count;
    uint8_t write;
    uint8_t flush;

    /* Prepared DMA state; the buffer never aliases caller memory. */
    void *buffer;
    uint32_t dma_pages;
    uint8_t retained_dma;
    uint16_t prdtl;
    hba_prdt_entry_t prdt[AHCI_PRDT_ENTRIES];

    /* Queueing, issue timestamp and completion. */
    uint64_t issued_ns; /* Zero until PxCI issue starts the deadline. */
    int slot;
    int finished;
    int status;
    wait_queue_t wq;
    list_head_t list;
} ahci_request_t;

typedef struct {
    /* Controller and port identity. */
    hba_mem_t *hba;
    hba_port_t *port;
    uint32_t pci_address;
    uint8_t port_no;
    _Alignas(2) ahci_identify_t identify;
    uint32_t logical_sector_bytes;
    uint8_t dma_supported;

    /* Controller-owned command memory and slot queues. */
    void *command_pages[3];
    list_head_t req_queue;
    list_head_t completed;
    ahci_request_t *active[32];
    spinlock_t lock;

    /* Interrupt and recovery state. */
    uint32_t pending_is; /* IRQ top half latches PxIS without taking lock. */
    uint8_t failed;
    uint8_t recovering;
} ahci_device_t;

typedef struct {
    ahci_device_t dev[AHCI_MAX_DEVICES];
    uint8_t count;
    uint8_t poll_fallback;
    uint8_t event_ready;
    irq_event_t event;
} ahci_manager_t;

#endif

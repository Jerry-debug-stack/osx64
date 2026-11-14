#ifndef OS_USB_HUB_H
#define OS_USB_HUB_H

/* USB 2.0 Chapter 11: hub-class requests and downstream-port fields. */
#define USB_HUB_REQ_GET_STATUS       0
#define USB_HUB_REQ_CLEAR_FEATURE    1
#define USB_HUB_REQ_SET_FEATURE      3
#define USB_HUB_REQ_GET_DESCRIPTOR   6
#define USB_HUB_REQ_CLEAR_TT_BUFFER   8
#define USB_HUB_REQ_RESET_TT          9
#define USB_HUB_DESC_TYPE            0x29

#define USB_HUB_STATUS_LOCAL_POWER   (1u << 0)
#define USB_HUB_STATUS_OVER_CURRENT  (1u << 1)
#define USB_HUB_FEAT_C_HUB_LOCAL_POWER  0
#define USB_HUB_FEAT_C_HUB_OVER_CURRENT 1

#define USB_HUB_PORT_CONNECTION      (1u << 0)
#define USB_HUB_PORT_ENABLE          (1u << 1)
#define USB_HUB_PORT_SUSPEND         (1u << 2)
#define USB_HUB_PORT_OVER_CURRENT    (1u << 3)
#define USB_HUB_PORT_RESET           (1u << 4)
#define USB_HUB_PORT_POWER           (1u << 8)
#define USB_HUB_PORT_LOW_SPEED       (1u << 9)
#define USB_HUB_PORT_HIGH_SPEED      (1u << 10)

#define USB_HUB_FEAT_PORT_RESET      4
#define USB_HUB_FEAT_PORT_POWER      8
#define USB_HUB_FEAT_C_CONNECTION    16
#define USB_HUB_FEAT_C_ENABLE        17
#define USB_HUB_FEAT_C_SUSPEND       18
#define USB_HUB_FEAT_C_OVER_CURRENT  19
#define USB_HUB_FEAT_C_RESET         20

#endif

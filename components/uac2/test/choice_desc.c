// The driver copy and its USB host stubs as one unit (see test_parse.c), with a function that replays a descriptor.

#include "uac_host.c"  // unity build: the functions used are static
#include "host_usb.h"
#include "choice_desc.h"

static void test_on_submit(usb_transfer_t *transfer)
{
    (void)transfer;
}

int load_descriptor(const char *path, int high_speed, struct desc_iface *out, int max)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return -1;
    }
    static uint8_t raw[8192];
    const size_t len = fread(raw, 1, sizeof(raw), file);
    fclose(file);
    if (len < sizeof(usb_config_desc_t)) {
        return -1;
    }
    g_config = (const usb_config_desc_t *)raw;
    g_speed = high_speed ? USB_SPEED_HIGH : USB_SPEED_FULL;

    s_uac_driver = calloc(1, sizeof(uac_driver_t));
    STAILQ_INIT(&s_uac_driver->uac_devices_tailq);
    STAILQ_INIT(&s_uac_driver->uac_ifaces_tailq);
    s_uac_driver->client_handle = (usb_host_client_handle_t)1;

    uac_device_t *uac_device = NULL;
    if (_uac_host_device_add(1, (usb_device_handle_t)1, g_config, &uac_device) != ESP_OK) {
        return -1;
    }
    int count = 0;
    int offset = 0;
    const usb_intf_desc_t *intf = GET_NEXT_INTERFACE_DESC(g_config, g_config->wTotalLength, offset);
    while (intf != NULL && count < max) {
        if (intf->bInterfaceClass == USB_CLASS_AUDIO && intf->bInterfaceSubClass == UAC_SUBCLASS_AUDIOSTREAMING &&
                intf->bAlternateSetting == 0) {
            uac_iface_t *iface = NULL;
            if (uac_host_interface_add(uac_device, intf->bInterfaceNumber, &iface) == ESP_OK) {
                struct desc_iface *dst = &out[count++];
                memset(dst, 0, sizeof(*dst));
                dst->info = iface->dev_info;
                for (int i = 0; i < iface->dev_info.iface_alt_num && i < 32; i++) {
                    dst->alts[i] = iface->iface_alt[i].dev_alt_param;
                }
            }
        }
        intf = GET_NEXT_INTERFACE_DESC(intf, g_config->wTotalLength, offset);
    }
    return count;
}

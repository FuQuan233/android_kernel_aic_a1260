/* SPDX-License-Identifier: GPL-2.0-only */
/* Type-safe Linux 6.18 adapters. The firmware is single-link and STA-only. */
#include <linux/inetdevice.h>

/* Board compatibility command for Android's SETSUSPENDMODE, not a claim
 * to implement the unrelated legacy Google/MediaTek vendor operations.
 */
#define MT6580_VENDOR_ID 0x000ce7
#define MT6580_VENDOR_SUSPEND_MODE 0x1260
#define MT6580_ATTR_SUSPEND_MODE 1

static WLAN_STATUS mt6580_arp_oid(P_ADAPTER_T adapter, PVOID buffer,
    UINT_32 length, PUINT_32 used)
{
    P_CMD_SET_NETWORK_ADDRESS_LIST cmd = buffer;

    *used = sizeof(*cmd);
    if (length != sizeof(*cmd) || cmd->ucAddressCount > 1 ||
        cmd->ucNetTypeIndex != NETWORK_TYPE_AIS_INDEX)
        return WLAN_STATUS_INVALID_DATA;
    /* Use the documented firmware layout directly. The old NDIS address
     * walker has structure-sized pointer arithmetic and cannot be reused.
     * Completion means command submission; packet tests qualify filtering.
     */
    return wlanSendSetQueryCmd(adapter, CMD_ID_SET_IP_ADDRESS,
        TRUE, FALSE, TRUE, nicCmdEventSetCommon, nicOidCmdTimeoutCommon,
        sizeof(*cmd), buffer, buffer, length);
}

static int mt6580_update_arp_filter(P_GLUE_INFO_T g)
{
    GL_HIF_INFO_T *h = &g->rHifInfo;
    CMD_SET_NETWORK_ADDRESS_LIST cmd = {0};
    struct in_device *in_dev;
    struct in_ifaddr *ifa;
    __be32 address = 0;
    bool multiple = false;
    UINT_32 used;
    WLAN_STATUS status;

    if (h->pm_arp_requested && g->prAdapter->fgEnArpFilter &&
        g->eParamMediaStateIndicated == PARAM_MEDIA_STATE_CONNECTED) {
        rcu_read_lock();
        in_dev = __in_dev_get_rcu(g->prDevHandler);
        if (in_dev) {
            in_dev_for_each_ifa_rcu(ifa, in_dev) {
                if (!ifa->ifa_local)
                    continue;
                if (address && address != ifa->ifa_local) {
                    multiple = true;
                    break;
                }
                address = ifa->ifa_local;
            }
        }
        rcu_read_unlock();
    }
    /* Qualify the stock single-IPv4 case first. With no address or several
     * addresses retain normal ANY receive behaviour, never filter against
     * a stale or incomplete address list. DHCP/IPv6 are not disabled.
     */
    if (multiple)
        address = 0;
    if (h->pm_arp_active == !!address && h->pm_arp_ipv4 == address)
        return 0;
    cmd.ucNetTypeIndex = NETWORK_TYPE_AIS_INDEX;
    cmd.ucAddressCount = !!address;
    memcpy(cmd.arNetAddress[0].aucIpAddr, &address, sizeof(address));
    status = kalIoctl(g, mt6580_arp_oid, &cmd, sizeof(cmd),
        FALSE, FALSE, TRUE, FALSE, &used);
    h->pm_arp_error = status == WLAN_STATUS_SUCCESS ? 0 : -EIO;
    if (h->pm_arp_error)
        return h->pm_arp_error;
    h->pm_arp_active = !!address;
    h->pm_arp_ipv4 = address;
    h->pm_arp_updates++;
    return 0;
}

static const struct nla_policy mt6580_suspend_policy[2] = {
    [MT6580_ATTR_SUSPEND_MODE] = NLA_POLICY_MAX(NLA_U8, 1),
};

static int mt6580_vendor_suspend(struct wiphy *w, struct wireless_dev *wdev,
    const void *data, int length)
{
    P_GLUE_INFO_T g = wiphy_priv(w);
    struct nlattr *attrs[2];
    int error;

    if (!wdev || wdev->netdev != g->prDevHandler || !g->u4ReadyFlag ||
        (g->ulFlag & GLUE_FLAG_HALT))
        return -ENODEV;
    error = nla_parse(attrs, 1, data, length, mt6580_suspend_policy, NULL);
    if (error)
        return error;
    if (!attrs[MT6580_ATTR_SUSPEND_MODE])
        return -EINVAL;
    g->rHifInfo.pm_arp_requested = nla_get_u8(attrs[MT6580_ATTR_SUSPEND_MODE]);
    return mt6580_update_arp_filter(g);
}

static const struct wiphy_vendor_command mt6580_power_vendor_commands[] = {
    {
        .info = { .vendor_id = MT6580_VENDOR_ID,
                  .subcmd = MT6580_VENDOR_SUSPEND_MODE },
        .flags = WIPHY_VENDOR_CMD_NEED_NETDEV | WIPHY_VENDOR_CMD_NEED_RUNNING,
        .doit = mt6580_vendor_suspend,
        .policy = mt6580_suspend_policy,
        .maxattr = 1,
    },
};

#ifdef CONFIG_PM
/* NL80211's ANY mode retains normal firmware operation and wakes the AP
 * on its ordinary HIF interrupt. No packet pattern, GTK/ARP offload or
 * CONN/DDR power removal is implied. PSM still uses real firmware events.
 */
static void mt6580_set_wakeup(struct wiphy *w, bool enabled)
{
    P_GLUE_INFO_T g = wiphy_priv(w);

    device_set_wakeup_enable(g->rHifInfo.Dev, enabled);
}

static int mt6580_suspend(struct wiphy *w, struct cfg80211_wowlan *wow)
{
    P_GLUE_INFO_T g = wiphy_priv(w);
    GL_HIF_INFO_T *h = &g->rHifInfo;
    int error;

    if (!wow)
        return 0; /* cfg80211 has already left the network. */
    if (!wow->any || !device_may_wakeup(h->Dev))
        return -EOPNOTSUPP;
    if (h->irq <= 0 || !g->u4ReadyFlag || (g->ulFlag & GLUE_FLAG_HALT))
        return -ENODEV;
    if (g->prScanRequest)
        return -EBUSY;
    if (h->wake_armed)
        return -EBUSY;
    /* Android sets this once per screen-policy change, not on every IRQ
     * resume. Refresh a changed DHCP address here; ordinary resume leaves
     * filtering intact until Android clears SETSUSPENDMODE.
     */
    error = mt6580_update_arp_filter(g);
    if (error)
        return error;
    error = enable_irq_wake(h->irq);
    h->pm_error = error;
    if (error)
        return error;
    h->pm_fw_owned = READ_ONCE(g->prAdapter->fgIsFwOwn);
    h->pm_sleepy = READ_ONCE(g->prAdapter->fgWiFiInSleepyState);
    h->pm_flags = READ_ONCE(g->ulFlag);
    h->pm_whlpcr = HIF_REG_READL(h, MCR_WHLPCR);
    WRITE_ONCE(h->wake_armed, true);
    h->pm_suspends++;
    return 0;
}

static int mt6580_resume(struct wiphy *w)
{
    P_GLUE_INFO_T g = wiphy_priv(w);
    GL_HIF_INFO_T *h = &g->rHifInfo;
    int error;

    if (!h->wake_armed)
        return 0;
    error = disable_irq_wake(h->irq);
    h->pm_error = error;
    if (error)
        return error;
    WRITE_ONCE(h->wake_armed, false);
    h->pm_resumes++;
    return 0;
}
#endif

/* Cached observations only: a diagnostic read must not wake the radio or
 * read HIF registers while the normal firmware ownership state can change.
 */
static ssize_t pm_state_show(struct device *dev,
    struct device_attribute *attribute, char *buffer)
{
    struct net_device *n = to_net_dev(dev);
    P_GLUE_INFO_T g = wiphy_priv(n->ieee80211_ptr->wiphy);
    GL_HIF_INFO_T *h = &g->rHifInfo;

    return sysfs_emit(buffer,
        "wake_armed=%u irq=%d suspends=%u resumes=%u irqs_while_armed=%u error=%d suspend_fw_owned=%u suspend_sleepy=%u suspend_flags=%08x suspend_whlpcr=%08x fw_owned=%u sleepy=%u power_refs=%u "
        "arp_requested=%u arp_active=%u arp_ipv4=%pI4 arp_updates=%u arp_error=%d rx_data=%u rx_events=%u rx_warnings=%u\n",
        READ_ONCE(h->wake_armed), h->irq, READ_ONCE(h->pm_suspends),
        READ_ONCE(h->pm_resumes), READ_ONCE(h->pm_irqs), READ_ONCE(h->pm_error),
        READ_ONCE(h->pm_fw_owned), READ_ONCE(h->pm_sleepy), READ_ONCE(h->pm_flags),
        READ_ONCE(h->pm_whlpcr), READ_ONCE(g->prAdapter->fgIsFwOwn),
        READ_ONCE(g->prAdapter->fgWiFiInSleepyState),
        READ_ONCE(g->prAdapter->u4PwrCtrlBlockCnt),
        READ_ONCE(h->pm_arp_requested), READ_ONCE(h->pm_arp_active),
        &h->pm_arp_ipv4, READ_ONCE(h->pm_arp_updates), READ_ONCE(h->pm_arp_error),
        READ_ONCE(h->pm_rx_data), READ_ONCE(h->pm_rx_events),
        READ_ONCE(h->pm_rx_warnings));
}
static DEVICE_ATTR_RO(pm_state);

static int mt6580_change_iface(struct wiphy *w, struct net_device *n,
    enum nl80211_iftype type, struct vif_params *p)
{
    if (type != NL80211_IFTYPE_STATION) return -EOPNOTSUPP;
    return mtk_cfg80211_change_iface(w, n, type, NULL, p);
}
static int mt6580_add_key(struct wiphy *w, struct wireless_dev *d, int link,
    u8 index, bool pairwise, const u8 *mac, struct key_params *p)
{
    if (link > 0 || !d->netdev) return -EOPNOTSUPP;
    return mtk_cfg80211_add_key(w, d->netdev, index, pairwise, mac, p);
}
static int mt6580_get_key(struct wiphy *w, struct wireless_dev *d, int link,
    u8 index, bool pairwise, const u8 *mac, void *cookie,
    void (*callback)(void *, struct key_params *))
{
    if (link > 0 || !d->netdev) return -EOPNOTSUPP;
    return mtk_cfg80211_get_key(w, d->netdev, index, pairwise, mac, cookie, callback);
}
static int mt6580_del_key(struct wiphy *w, struct wireless_dev *d, int link,
    u8 index, bool pairwise, const u8 *mac)
{
    if (link > 0 || !d->netdev) return -EOPNOTSUPP;
    return mtk_cfg80211_del_key(w, d->netdev, index, pairwise, mac);
}
static int mt6580_default_key(struct wiphy *w, struct net_device *n, int link,
    u8 index, bool unicast, bool multicast)
{
    if (link > 0) return -EOPNOTSUPP;
    return mtk_cfg80211_set_default_key(w, n, index, unicast, multicast);
}
static int mt6580_default_mgmt_key(struct wiphy *w, struct wireless_dev *d,
    int link, u8 index)
{
    return -EOPNOTSUPP; /* This BSP has no protected-management-frame support. */
}
static int mt6580_get_station(struct wiphy *w, struct wireless_dev *d,
    const u8 *mac, struct station_info *s)
{
    if (!d->netdev) return -EOPNOTSUPP;
    return mtk_cfg80211_get_station(w, d->netdev, (u8 *)mac, s);
}
static int mt6580_remain_on_channel(struct wiphy *w, struct wireless_dev *d,
    struct ieee80211_channel *c, unsigned int duration, u64 *cookie,
    const u8 *rx_addr)
{
    if (rx_addr) return -EOPNOTSUPP;
    return mtk_cfg80211_remain_on_channel(w, d, c, duration, cookie);
}
static int mt6580_mgmt_tx(struct wiphy *w, struct wireless_dev *d,
    struct cfg80211_mgmt_tx_params *p, u64 *cookie)
{
    return mtk_cfg80211_mgmt_tx(w, d, p->chan, p->offchan, p->wait,
        p->buf, p->len, p->no_cck, p->dont_wait_for_ack, cookie);
}
static void mt6580_mgmt_registrations(struct wiphy *w, struct wireless_dev *d,
    struct mgmt_frame_regs *regs)
{
    mtk_cfg80211_mgmt_frame_register(w, d, MAC_FRAME_PROBE_REQ,
        regs->interface_stypes & BIT(IEEE80211_STYPE_PROBE_REQ >> 4));
    mtk_cfg80211_mgmt_frame_register(w, d, MAC_FRAME_ACTION,
        regs->interface_stypes & BIT(IEEE80211_STYPE_ACTION >> 4));
}

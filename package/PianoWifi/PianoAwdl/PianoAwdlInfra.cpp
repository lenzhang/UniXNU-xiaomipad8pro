// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shadow IO80211InfraProtocol for PianoAwdlController.
// Never registers a BSD interface, Skywalk channel, or IORegistry service so
// PianoWifi80211 retains exclusive ownership of en0.
#include "PianoAwdlInfra.h"
#include "PianoAwdlRadio.h"

#include <string.h>

namespace {

// Exported non-virtual setter in 26C5035r IO80211Family (sets _ivars->_role).
extern "C" void appleSetInterfaceRole(IO80211SkywalkInterface *iface, unsigned int role)
    __asm__("__ZN23IO80211SkywalkInterface16setInterfaceRoleEj");

// Non-virtual in 26C91 IO80211Family: names itself after getBSDInterface() once and keeps that name.
extern "C" const char *appleBSDName(IO80211SkywalkInterface *iface)
    __asm__("__ZN23IO80211SkywalkInterface10getBSDNameEv");

constexpr unsigned int kInfraInterfaceRole = 1u;

}  // namespace

OSDefineMetaClassAndStructors(PianoAwdlInfra, IO80211InfraProtocol)

bool PianoAwdlInfra::initShadow(IO80211Controller *controller)
{
  if (!controller) return false;
  if (!IO80211InfraInterface::init()) return false;
  __atomic_store_n(&controller_, controller, __ATOMIC_RELEASE);
  appleSetInterfaceRole(this, kInfraInterfaceRole);
  return true;
}

void PianoAwdlInfra::detachShadow()
{
  __atomic_store_n(&controller_, static_cast<IO80211Controller *>(nullptr), __ATOMIC_RELEASE);
}

// en0 belongs to PianoWifiEthernet. The shadow lends its ifnet to the naming call only, so no Skywalk
// path (reportLinkStatus, enable, setLinkLayerAddress) can reach en0 through the shadow.
bool PianoAwdlInfra::adoptBSDName(const char *name)
{
  ifnet_t ifp = nullptr;
  if (ifnet_find_by_name(name, &ifp) != 0) return false;
  namingIfnet_ = ifp;
  const bool named = strcmp(appleBSDName(this), name) == 0;
  namingIfnet_ = nullptr;
  ifnet_release(ifp);
  return named;
}

__ifnet *PianoAwdlInfra::getBSDInterface() const
{
  return namingIfnet_;
}

void PianoAwdlInfra::free()
{
  detachShadow();
  IO80211InfraInterface::free();
}

void PianoAwdlInfra::postMessage(unsigned int, void *, unsigned long, bool) {}

void PianoAwdlInfra::postMessageOutOfOrder(unsigned int, void *, unsigned long, bool) {}

IO80211LinkState PianoAwdlInfra::linkState()
{
  // Binary-verified 26C5035r IO80211InfraInterface::setLinkStateInternal: 1 = down, 2 = up.
  return static_cast<IO80211LinkState>(getAssocState() ? 2u : 1u);
}

void PianoAwdlInfra::setScanningState(unsigned int, bool, apple80211_scan_data *, int) {}

void PianoAwdlInfra::setDataPathState(bool) {}

IO80211Controller *PianoAwdlInfra::getController()
{
  return __atomic_load_n(&controller_, __ATOMIC_ACQUIRE);
}

IOReturn PianoAwdlInfra::updateLinkParameters(apple80211_interface_availability *)
{
  return kIOReturnSuccess;
}

void PianoAwdlInfra::updateInterfaceCoexRiskPct(unsigned long long) {}

void PianoAwdlInfra::setLQM(unsigned long long) {}

void PianoAwdlInfra::updateLinkStatus() {}

void PianoAwdlInfra::updateLinkStatusGated() {}

bool PianoAwdlInfra::getAssocState()
{
  if (!getController()) return false;
  piano_wifi_sta_state sta{};
  return piano_wifi_awdl_get_sta_state(&sta) == 0 && sta.associated != 0u;
}

IOReturn PianoAwdlInfra::setMacAddress(mloAddrArray &)
{
  return kIOReturnUnsupported;
}

IOReturn PianoAwdlInfra::getCHANNEL(apple80211_channel_data *out)
{
  if (!out) return kIOReturnBadArgument;
  if (!getController()) return kIOReturnNotReady;
  piano_wifi_sta_state sta{};
  if (piano_wifi_awdl_get_sta_state(&sta) != 0) return kIOReturnNotReady;
  return piano_awdl::fillInfraChannelData(out, 16u, sta) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn PianoAwdlInfra::getOP_MODE(apple80211_opmode_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_awdl::fillOpModeData(out, 8u) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn PianoAwdlInfra::getSUPPORTED_CHANNELS(apple80211_sup_channel_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_awdl::fillSupportedChannels(reinterpret_cast<uint8_t *>(out),
                                              piano_awdl::kSupportedChannelsMinBytes)
             ? kIOReturnSuccess
             : kIOReturnBadArgument;
}

IOReturn PianoAwdlInfra::getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *out)
{
  return getSUPPORTED_CHANNELS(out);
}

IOReturn PianoAwdlInfra::getHT_CAPABILITY(apple80211_ht_capability *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_awdl::fillHtCapability(out, 32u, getController() != nullptr)
             ? kIOReturnSuccess
             : kIOReturnNotReady;
}

IOReturn PianoAwdlInfra::getVHT_CAPABILITY(apple80211_vht_capability *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_awdl::fillVhtCapability(out, 18u, getController() != nullptr)
             ? kIOReturnSuccess
             : kIOReturnNotReady;
}

IOReturn PianoAwdlInfra::getCHANNELS_INFO(apple80211_channels_info *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_awdl::fillChannelsInfo(reinterpret_cast<uint8_t *>(out),
                                         piano_awdl::kChannelsInfoBytes)
             ? kIOReturnSuccess
             : kIOReturnBadArgument;
}

IOReturn PianoAwdlInfra::getCOUNTRY_CHANNELS_INFO(apple80211_channels_info *out)
{
  return getCHANNELS_INFO(out);
}

IOReturn PianoAwdlInfra::getSIB_COEX_STATUS(apple80211_sib_coex_status *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_awdl::fillSibCoexStatus(out, 8u) ? kIOReturnSuccess : kIOReturnBadArgument;
}

#include "AppleInfraStubsDef26C5035r.inc"

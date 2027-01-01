// SPDX-License-Identifier: BSD-2-Clause-Patent
// PowerValues and #618 vectors adapted to Xiaomi units and two parallel gauges.
static void checkPower(int mv, int ma, int input, int battery, int load) {
    auto *tel = dict("PowerTelemetryData");
    CHECK(tel && tel->getCount() == 5);
    CHECK(value(tel, "SystemVoltageIn", mv, 64));
    CHECK(value(tel, "SystemCurrentIn", ma, 64));
    CHECK(value(tel, "SystemPowerIn", input, 64));
    CHECK(value(tel, "BatteryPower", battery, 64));
    CHECK(value(tel, "SystemLoad", load, 64));
}

static void checkAdapter(const char *description, int family) {
    auto *a = dict("AdapterDetails");
    CHECK(a && raw() && raw()->getCount() == 1 && raw()->getObject(0) == a);
    auto *desc = a ? dynamic_cast<OSString *>(a->getObject("Description")) : nullptr;
    CHECK(desc && desc->string() == description);
    CHECK(value(a, "FamilyCode", family));
}

static void checkBank(unsigned cycles, unsigned percent) {
    auto *pack = gBattery->child;
    auto *bank = pack ? pack->child : nullptr;
    auto *data = dict("BatteryData");
    CHECK(pack && pack->registered_ && bank && bank->registered_);
    auto prop = [](IOService *node, const char *key) {
        return node ? dynamic_cast<OSNumber *>(node->getProperty(key)) : nullptr;
    };
    CHECK(prop(pack, "ID") && prop(pack, "ID")->value() == 0);
    CHECK(prop(pack, "BankCount") && prop(pack, "BankCount")->value() == 1);
    CHECK(prop(bank, "ID") && prop(bank, "ID")->value() == 0);
    CHECK(data && pack && bank && pack->getProperty("BatteryData") == data && bank->getProperty("BatteryData") == data);
    CHECK(value(data, "CycleCount", cycles) && value(data, "StateOfCharge", percent));
    CHECK(value(data, "Temperature", 3120, 64) && value(data, "VirtualTemperature", 3120, 64));
    CHECK(value(data, "FullChargeCapacity", 9000) && value(data, "AppleRawCurrentCapacity", percent * 90));
    auto *serial = data ? dynamic_cast<OSString *>(data->getObject("Serial")) : nullptr;
    CHECK(serial && serial->string() == kLogicalBatterySerial);
}

int main() {
    PianoPower owner;
    auto &m = owner.fMca;
    auto &c = owner.fContract;
    auto &packs = owner.fPack;
    auto set = [&](int field, int n) { m.valid |= 1u << field; m.value[field] = n; };
    PortState port;
    port.ok = port.sourceSeen = port.attached = true;
    port.rpBits = 2;
    auto publish = [&](uint64_t now) {
        tick = now;
        owner.fPackContinuousMs = now;
        owner.fBattery = combinePacks(packs, 2);
        owner.publishBattery(now/1000, &port);
    };
    publish(0);
    CHECK(!owner.child && !gBattery);
    CHECK(owner.getProperty("TelemetryValid") == kOSBooleanFalse && !owner.getProperty("LastValidSampleUptimeMS"));
    for (auto &p : packs) {
        p.ok = true;
        p.cycles = 0xffff;
        p.remainingMah = 3690;
        p.fullMah = 4500;
        p.designMah = 4600;
        p.voltageMv = 4000;
        p.currentMa = p.averageMa = 750;
        p.tempDeciC = 312;
        p.timeToFull = 51;
        p.timeToEmpty = 120;
    }
    packs[1].timeToFull = 61;
    packs[1].timeToEmpty = 100;
    set(McaChargeEnable, 1);
    set(McaBusVoltage, 8950000);
    set(McaBusCurrent, 2400000);
    c.valid = c.status_valid = c.connected = c.sink = c.pd = 1;
    c.protocol = PIANO_CONTRACT_FIXED;
    c.updated_ms = 10000;
    c.mv = 9000; c.ma = 3000;
    c.object = 3; c.pdos = 4;
    c.source_pdo[0] = (100u << 10) | 300;
    c.source_pdo[1] = 1u << 30; // battery PDO omitted
    c.source_pdo[2] = (180u << 10) | 300;
    c.source_pdo[3] = 0xc0000000u | (110u << 17) | (33u << 8) | 100;
    publish(10000);
    CHECK(gBattery && gBattery->registered_ && !gBattery->child);
    CHECK(value(dict("BatteryData"), "FullChargeCapacity", 9000) && !number(dict("BatteryData"), "CycleCount"));
    CHECK(flag("TelemetryValid", true) && flag("AdapterContractKnown", true));
    auto *refresh = dynamic_cast<OSNumber *>(owner.getProperty("LastRefreshUptimeMS"));
    auto *last = dynamic_cast<OSNumber *>(owner.getProperty("LastValidSampleUptimeMS"));
    CHECK(refresh && last && refresh->value() == 10000 && last->value() == 10000);
    CHECK(owner.getProperty("AdapterContractKnown") == kOSBooleanTrue);
    CHECK(gBattery->isCharging() && gBattery->remaining == 61);
    checkAdapter("PD", kIOPSFamilyCodeUSBCPD);
    checkPower(8950, 2400, 21480, 6000, 15480);
    auto *a = dict("AdapterDetails");
    auto *menu = dynamic_cast<OSArray *>(a->getObject("UsbHvcMenu"));
    CHECK(value(a, "Watts", 27) && value(a, "PMUConfiguration", 3000));
    CHECK(menu && menu->getCount() == 3 && value(a, "UsbHvcHvcIndex", 1));
    auto *pps = menu ? dynamic_cast<OSDictionary *>(menu->getObject(2)) : nullptr;
    CHECK(value(pps, "Index", 2) && value(pps, "MaxVoltage", 11000) && value(pps, "MaxCurrent", 5000));
    for (auto &p : packs) p.cycles = 0;
    IOService::rejectParent = gBattery;
    publish(10010);
    CHECK(!gBattery->child);
    IOService::rejectParent = nullptr;
    publish(10020);
    checkBank(0, 82);
    c.source_pdo[1] = 0x80000000u | (240u << 20) | 200;
    c.pdos = 2; c.object = 1; c.mv = 5000;
    packs[0].cycles = 38;
    publish(11020);
    a = dict("AdapterDetails");
    menu = dynamic_cast<OSArray *>(a->getObject("UsbHvcMenu"));
    CHECK(menu && menu->getCount() == 2 && value(a, "UsbHvcHvcIndex", 0));
    CHECK(menu && value(dynamic_cast<OSDictionary *>(menu->getObject(1)), "MaxVoltage", 12000));
    checkBank(38, 82);
    packs[0].cycles = 0xffff;
    c = {};
    set(McaType, PIANO_CHG_T_CDP);
    publish(12020);
    checkAdapter("USB CDP", kIOPSFamilyCodeUSBChargingPortDownstream);
    CHECK(!dict("AdapterDetails")->getObject("UsbHvcMenu") && flag("AdapterContractKnown", false));
    checkBank(38, 82);

    Pump pump;
    gCpSess = &pump;
    pump.st.state = PIANO_CPS_CC;
    pump.plan.owns_volt = 1;
    pump.drv.adc.valid = 1;
    pump.drv.adc.ibus_ma = 4000;
    pump.drv.adc.vbus_mv = 10900;
    pump.sys.buck_ibus_valid = 1;
    pump.sys.buck_ibus_ma = 120;
    set(McaChargeEnable, 0);
    pump.sys.apdo_max_mv = 11000;
    pump.sys.apdo_ma = 5000;
    publish(13020);
    a = dict("AdapterDetails");
    CHECK(value(a, "AdapterVoltage", 10900) && value(a, "Current", 4120) && value(a, "Watts", 55));
    checkAdapter("PD PPS", kIOPSFamilyCodeUSBCPD);
    checkPower(10900, 4120, 44908, 6000, 38908);
    CHECK(gBattery->isCharging());
    gCpSess = nullptr;
    set(McaChargeEnable, 1);
    auto &link = owner.fLink;
    link.cfg.limit = 1; link.st.hold = 1;
    publish(13100);
    CHECK(!gBattery->isCharging() && flag("FullyCharged", false) && gBattery->remaining == -1);
    checkReason(1u << 24);
    link.st.hold = 0;
    publish(13200);
    CHECK(gBattery->isCharging() && gBattery->remaining == 61);
    checkReason(0);
    const unsigned before = gBattery->statusUpdates;
    // #618: weak supply burst, then a stable second.
    for (unsigned dt = 25; dt < 1000; dt += 25) {
        set(McaBusVoltage, dt % 50 ? 4971000 : 4260000);
        set(McaBusCurrent, dt % 50 ? 397000 : 0);
        publish(13200 + dt);
        CHECK(gBattery->statusUpdates == before);
    }
    publish(14199); CHECK(gBattery->statusUpdates == before);
    last = dynamic_cast<OSNumber *>(owner.getProperty("LastValidSampleUptimeMS"));
    CHECK(last && last->value() == 14199);
    publish(14200); CHECK(gBattery->statusUpdates == before + 1);
    for (unsigned dt = 25; dt < 1000; dt += 25) {
        publish(14200 + dt);
        CHECK(gBattery->statusUpdates == before + 1);
    }
    publish(15200); CHECK(gBattery->statusUpdates == before + 2);
    for (auto &p : packs) p.remainingMah -= 45;
    publish(15201); CHECK(gBattery->statusUpdates == before + 3);
    for (auto &p : packs) p.currentMa = p.averageMa = -500;
    // a load above the charger's power: "charging" stands for a minute, then the battery is seen to run down (33.8)
    publish(15202); CHECK(gBattery->isCharging());
    publish(75200); CHECK(gBattery->isCharging());
    publish(75201); CHECK(!gBattery->isCharging());
    set(McaBusCurrent, -1000);
    publish(76202); checkPower(4971, 0, 0, -4000, 4000);
    CHECK(value(dict("BatteryData"), "AvgTimeToEmpty", 100) && gBattery->remaining == -1);
    port.sourceSeen = false;
    publish(76203);
    CHECK(!gBattery->IOPMPowerSource::external && gBattery->remaining == 100);
    CHECK(raw() && raw()->getCount() == 0 && dict("AdapterDetails")->getCount() == 0);
    checkReason(0);
    checkPower(0, 0, 0, -4000, 4000);
    checkBank(38, 81);
    const auto stale = gBattery->statusUpdates;
    for (auto &p : packs) p.ok = false;
    publish(76204);
    CHECK(flag("TelemetryValid", false) && gBattery->capacity == 81);
    CHECK(owner.getProperty("TelemetryValid") == kOSBooleanFalse && !owner.getProperty("LastValidSampleUptimeMS"));
    CHECK(dict("PowerTelemetryData") && dict("PowerTelemetryData")->getCount() == 0);
    CHECK(gBattery->statusUpdates == stale + 1);
    publish(76205); CHECK(gBattery->statusUpdates == stale + 1);
    for (auto &p : packs) p.ok = true;
    publish(76206);
    CHECK(flag("TelemetryValid", true) && gBattery->statusUpdates == stale + 2);
    port.sourceSeen = true;
    for (auto &p : packs) p.currentMa = 500;
    set(McaBusVoltage, 5000000);
    set(McaBusCurrent, 100000);
    for (int type : {PIANO_CHG_T_DCP, PIANO_CHG_T_HVDCP, PIANO_CHG_T_TYPEC, PIANO_CHG_T_SDP, PIANO_CHG_T_PPS}) {
        set(McaType, type);
        publish(tick + 1000);
        switch (type) {
        case PIANO_CHG_T_DCP: checkAdapter("USB DCP", kIOPSFamilyCodeUSBChargingPortDedicated); break;
        case PIANO_CHG_T_HVDCP: checkAdapter("QC", kIOPSFamilyCodeUSBChargingPortDedicated); break;
        case PIANO_CHG_T_TYPEC: checkAdapter("USB-C", kIOPSFamilyCodeUSBCTypeC); break;
        case PIANO_CHG_T_SDP: checkAdapter("USB", kIOPSFamilyCodeUSBHost); break;
        case PIANO_CHG_T_PPS: checkAdapter("PD PPS", kIOPSFamilyCodeUSBCPD); break;
        }
    }
    checkPower(5000, 100, 500, 4000, 0);
    port.rpBits = 0;
    set(McaIcl, 1250);
    publish(tick + 1000);
    a = dict("AdapterDetails");
    CHECK(value(a, "Current", 1250) && value(dict("PowerTelemetryData"), "SystemCurrentIn", 100, 64));
    link.st.attached = 1;
    link.st.hv = PIANO_CHG_HV_ON;
    link.st.hv_qc = 1;
    link.st.hv_ma = 1600;
    link.in.valid = PIANO_CHG_IN_BUS;
    link.in.bus_mv = 8960;
    set(McaBusVoltage, 8960000);
    publish(tick + 1000);
    a = dict("AdapterDetails");
    CHECK(value(a, "AdapterVoltage", 8960) && value(a, "Current", 1600) && value(a, "Watts", 14));
    checkPower(8960, 100, 896, 4000, 0);
    printf("AppleSmartBattery: %d checks, %d failures, %u announcements in 2s burst + steady\n",
           checks, failures, stale - before - 4);
    return failures != 0;
}

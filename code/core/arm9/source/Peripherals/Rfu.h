#pragma once

unsigned rfu_install(u32 gameCode, u8 revision);
struct RfuRadioReport {
    u32 stage, initCode, rfPinsStatus, powerClock;
};
RfuRadioReport rfu_radioReport();

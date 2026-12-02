#pragma once

void rfu_radioRegister();
void rfu_radioUpdate(bool isVBlank);
bool rfu_radioIsActive();
bool rfu_radioWantsFastPoll();

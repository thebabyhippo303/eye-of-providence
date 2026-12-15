// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GS  unit check of NetplayView::mask_addresses (netplay_ui.hpp): no address-shaped text from user/netplay.status reaches the menu.
#include "retro_theme.hpp"
#include "netplay_ui.hpp"
#include <cstdio>
int main(){ int bad=0; auto t=[&](const char* in,const char* want){auto got=nimbus::sagas::NetplayView::mask_addresses(in);bool ok=got==want;bad+=!ok;std::printf("%s | %s -> %s\n",ok?"ok  ":"FAIL",in,got.c_str());};
 t("No answer from 192.0.2.126:27960 in 60 s (host running?)","No answer from <address> in 60 s (host running?)");
 t("198.51.100.95","<address>"); t("direct to [2001:db8:1::1]:41641 ok","direct to <address> ok"); t("2001:db8::1ff:fe23:4567:890a","<address>");
 t("ping 47 ms, field 12000","ping 47 ms, field 12000"); t("version 2.0.1 build 12:30","version 2.0.1 build 12:30"); t("DESYNC at 1.2.3","DESYNC at 1.2.3");
 t("via Kansas City 41 ms","via Kansas City 41 ms"); std::printf("%d failed\n",bad); return bad; }

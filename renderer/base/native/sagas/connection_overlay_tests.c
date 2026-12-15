// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "connection_overlay.h"
#include <assert.h>
int main(void) {
 assert(nimbus_connection_notice(0,"peer paused",1).icon==NIMBUS_CONNECTION_NONE);
 assert(nimbus_connection_notice(1,"running",0).icon==NIMBUS_CONNECTION_NONE);
 assert(nimbus_connection_notice(1,"running",1).icon==NIMBUS_CONNECTION_PAUSE);
 assert(nimbus_connection_notice(1,"peer paused",0).icon==NIMBUS_CONNECTION_PAUSE);
 assert(nimbus_connection_notice(1,"waiting for peer",0).icon==NIMBUS_CONNECTION_WAIT);
 assert(nimbus_connection_notice(1,"connection lost?",1).icon==NIMBUS_CONNECTION_DROP);
 assert(nimbus_connection_notice(1,"resyncing",1).icon==NIMBUS_CONNECTION_SYNC);
 assert(nimbus_connection_notice(1,"DESYNC",0).icon==NIMBUS_CONNECTION_SYNC);
 return 0;
}

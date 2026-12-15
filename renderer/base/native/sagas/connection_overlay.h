// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <string.h>
// C-compatible presentation policy. Connection silence is not a packet-loss measurement.
typedef enum NimbusConnectionIcon {
 NIMBUS_CONNECTION_NONE, NIMBUS_CONNECTION_PAUSE, NIMBUS_CONNECTION_WAIT,
 NIMBUS_CONNECTION_DROP, NIMBUS_CONNECTION_SYNC
} NimbusConnectionIcon;
typedef struct NimbusConnectionNotice { NimbusConnectionIcon icon; const char* label; } NimbusConnectionNotice;
static inline NimbusConnectionNotice nimbus_connection_notice(int active, const char* state, int local_paused) {
 NimbusConnectionNotice n={NIMBUS_CONNECTION_NONE,""};
 if(!active)return n;
 if(!strcmp(state,"connection lost?")||!strcmp(state,"ended")){n.icon=NIMBUS_CONNECTION_DROP;n.label="Connection interrupted";}
 else if(!strcmp(state,"DESYNC")||!strcmp(state,"resyncing")){n.icon=NIMBUS_CONNECTION_SYNC;n.label="Synchronizing";}
 else if(local_paused){n.icon=NIMBUS_CONNECTION_PAUSE;n.label="Paused here";}
 else if(!strcmp(state,"peer paused")){n.icon=NIMBUS_CONNECTION_PAUSE;n.label="Other player paused";}
 else if(!strcmp(state,"waiting for peer")||!strncmp(state,"waiting for",11)){n.icon=NIMBUS_CONNECTION_WAIT;n.label=!strcmp(state,"waiting for the host to start")?"Waiting for the host":"Waiting for players";}   // N-peer (Tag Team): "waiting for players", "waiting for the host to start"
 else if(!strncmp(state,"syncing",7)||!strncmp(state,"sending",7)||!strncmp(state,"receiving",9)||!strncmp(state,"measuring",9)||!strncmp(state,"connecting",10)||!strncmp(state,"contacting",10)){n.icon=NIMBUS_CONNECTION_SYNC;n.label="Starting the session";}
 return n;
}

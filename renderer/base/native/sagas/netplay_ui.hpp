// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Nimbus Netplay in the renderer (v5zj, 2026-10-30; 2.2 MENU lane): the game menu's Online page and the HUD's ping row read what the host
// publishes once a second through sagas_gx_netplay_stats (NpStats, live_io.h). Game-agnostic: nothing here depends on the game. No
// per-frame work while there is no session: the HUD and the page look at a cached struct.
// 2.2 (stale references in the menus): the page shows a fixed list of fields from NpStats only. Gone: the settings
// block that edited <working folder>/user/netplay.ini (every launcher session hands the host $NIMBUS_NETPLAY_INI, the launcher's own file,
// and --np-name: nimbushost_netplay.c np_load_ini / np_arg, launcher/trilogy_mode.inc spawn_game_bundled, so those rows changed nothing),
// the "join line" with this device's Tailscale and LAN addresses, the raw status-file rows and the old launcher's HOST GAME / JOIN GAME and
// command-line wording. Nothing address-shaped reaches the screen (mask_addresses; tests/netplay_privacy).
#include <imgui.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cctype>   // 2.0: mask_addresses
#include <string>
#include <vector>
#include <chrono>
#include "live_io.h"
#include "nimbus_ui.hpp"
#include "local2.hpp"   // 2.2 MENU: a window of a two-console LOCAL 2 PLAYERS session is not online (this page and the top chip say so)
namespace nimbus::sagas {
struct NetplayView {
 NpStats last{};bool have=false;std::chrono::steady_clock::time_point at{};   // the newest stats (renderer thread copy)
 //  nothing that has the shape of an address reaches the screen. IPv4 (with an optional:port) and IPv6 (hex
 // groups with two or more ':') become "<address>".
 static std::string mask_addresses(const std::string& in){
  std::string o;o.reserve(in.size());const size_t n=in.size();size_t i=0;
  auto hexc=[](char c){return std::isxdigit((unsigned char)c)!=0;};
  while(i<n){
   // IPv4: d{1,3}.d{1,3}.d{1,3}.d{1,3}(:port)?
   size_t j=i;int parts=0;bool ok=true;
   if(std::isdigit((unsigned char)in[i])&&(i==0||!std::isalnum((unsigned char)in[i-1]))){
    for(parts=0;parts<4;parts++){size_t k=j;while(k<n&&std::isdigit((unsigned char)in[k])&&k-j<3)k++;if(k==j){ok=false;break;}j=k;if(parts<3){if(j<n&&in[j]=='.')j++;else{ok=false;break;}}}
    if(ok&&parts==4&&!(j<n&&std::isdigit((unsigned char)in[j]))){if(j<n&&in[j]==':'){size_t k=j+1;while(k<n&&std::isdigit((unsigned char)in[k]))k++;if(k>j+1)j=k;}o+="<address>";i=j;continue;}
   }
   // IPv6: a run of hex digits and ':' (optionally in [ ]) with at least two ':'
   if((hexc(in[i])||in[i]==':'||in[i]=='[')&&(i==0||!std::isalnum((unsigned char)in[i-1]))){
    size_t k=i;if(in[k]=='[')k++;int colons=0;while(k<n&&(hexc(in[k])||in[k]==':'||in[k]=='.')){if(in[k]==':')colons++;k++;}
    if(k<n&&in[k]==']'){k++;if(k<n&&in[k]==':'){k++;while(k<n&&std::isdigit((unsigned char)in[k]))k++;}}
    if(colons>=2&&(k>=n||!std::isalnum((unsigned char)in[k]))){o+="<address>";i=k;continue;}
   }
   o+=in[i++];}
  return o;}
 // event log: state / message changes (desyncs, resyncs, refusals, disconnects), newest last, at most 12
 struct Event{unsigned long long field;std::string text;};std::vector<Event> events;std::string last_state,last_msg;
 void note(const NpStats& s){
  const bool changed=last_state!=s.state||last_msg!=s.message;
  last=s;have=true;at=std::chrono::steady_clock::now();
  if(changed){std::string t=s.state;if(s.message[0]){t+=": ";t+=s.message;}events.push_back({s.field,mask_addresses(t)});if(events.size()>12)events.erase(events.begin());last_state=s.state;last_msg=s.message;}
 }
 bool active()const{return have&&last.active;}
 double age_s()const{return have?std::chrono::duration<double>(std::chrono::steady_clock::now()-at).count():1e9;}
 static bool bad_state(const char* st){return !std::strncmp(st,"DESYNC",6)||!std::strcmp(st,"ended")||!std::strcmp(st,"refused")||std::strstr(st,"lost")!=nullptr;}
 static unsigned ping_rgb(double ms){return ms<0?nui::kText3:ms<60?nui::kGreen:ms<120?nui::kKi2:nui::kDangerText;}
 // The game menu's Online page. psp: the PSP games relay the game's own network traffic (no input delay of Nimbus's to show).
 void page(bool psp,bool private_rooms=false){
  using namespace nui;
  const bool session=have&&(last.active||age_s()<30);   // a session that just ended stays readable for a while
  const bool l2=local2_player()!=0;   // 2.2 MENU (LOCALPLAY item 2): the PSP two-window LOCAL 2 PLAYERS link uses this session, but it is not online
  head(l2?"LOCAL 2 PLAYERS":"ONLINE");
  if(!session){
   info_row("##np_none",kIcOnline,"Not in an online session","Online play starts in Nimbus, not in this menu");
   nui::note(private_rooms?"In Nimbus: Create a room or Join a room with a room code. This menu never pauses an online session.":"In Nimbus: Quick Match, Find Matches, Host Online, a join code or Host LAN. This menu never pauses an online session.");
   return;}
  const char* st=last.state;const unsigned sc=!std::strcmp(st,"running")?kGreen:bad_state(st)?kDangerText:kKi2;
  std::vector<Stat> rows;char b[160];
  auto cap=[](std::string t){if(!t.empty()&&std::islower((unsigned char)t[0]))t[0]=char(std::toupper((unsigned char)t[0]));return t;};
  rows.push_back({"Session",cap(st)+(last.active?"":" (over)"),sc});
  if(last.slot_count>2){std::snprintf(b,sizeof b,"Player %d of %d%s",last.slot+1,last.slot_count,last.is_host?", host":"");rows.push_back({"You",b});}
  else rows.push_back({"You",last.is_host?"Host (player 1)":"Joined (player 2)"});
  if(last.slot_count<=2)rows.push_back({"Other player",last.peer_name[0]?last.peer_name:"-"});
  {std::string via;   // the server city, also once the connection has gone direct (as the HUD names it)
   if(!std::strcmp(last.path,"relay")){via=std::string("Relay")+(last.relay_name[0]?std::string(", ")+last.relay_name:std::string());if(last.relay_ms>=0){std::snprintf(b,sizeof b,"  %.0f ms",last.relay_ms);via+=b;}}
   else if(!std::strcmp(last.path,"direct")||!std::strcmp(last.path,"punched"))via=std::string("Direct")+(last.relay_name[0]?std::string(" (met at ")+last.relay_name+")":std::string());
   if(!via.empty())rows.push_back({"Connection",via});}
  if(last.ping_ms>=0){std::snprintf(b,sizeof b,"%.0f ms   (95%% of the time under %.0f ms)",last.ping_ms,last.ping_p95_ms);rows.push_back({"Ping",b,ping_rgb(last.ping_p95_ms)});}else rows.push_back({"Ping","-",kText3});
  if(!psp){std::snprintf(b,sizeof b,"%d",last.delay_fields);rows.push_back({"Input delay",b});}
  if(last.stalls){std::snprintf(b,sizeof b,"%llu times, %.1f s in all",last.stalls,double(last.stall_ms)/1000.0);rows.push_back({"Waited for the others",b,last.stall_ms>1000?kKi2:kText});}
  stat_card(rows.data(),int(rows.size()));
  if(last.message[0])nui::note(mask_addresses(last.message),sc);   // 2.0 privacy: e.g. the joiner's "No answer from <address>"
  if(last.slot_count>2){   // N-peer sessions (Tag Team up to 4): every seat NpStats carries
   head("PLAYERS");Stat ps[4];int np=0;
   for(int i=0;i<last.slot_count&&i<4;i++){std::string v=last.peer_states[i][0]?std::string(last.peer_states[i]):std::string("-");
    if(i!=last.slot&&last.peer_ping_ms[i]>=0){std::snprintf(b,sizeof b,"  %.0f ms",last.peer_ping_ms[i]);v+=b;}
    char lab[48];std::snprintf(lab,sizeof lab,"%d  %s%s",i+1,last.peer_names[i][0]?last.peer_names[i]:"Player",i==last.slot?" (you)":"");
    rows_label_buf[i]=lab;ps[np++]={rows_label_buf[i].c_str(),v};}
   stat_card(ps,np);}
  if(!events.empty()){head("EVENTS");
   for(auto it=events.rbegin();it!=events.rend();++it){const bool bad=it->text.rfind("DESYNC",0)==0||it->text.find("lost")!=std::string::npos||it->text.rfind("refused",0)==0;nui::note(cap(it->text),bad?kDangerText:kText2);}}
  nui::note(l2?"Two consoles on this device, linked to each other. This menu never pauses the local 2 players session.":"This menu never pauses an online session.",kText3);
 }
 std::string rows_label_buf[4];   // the PLAYERS card's labels live here while the card is drawn
};
}

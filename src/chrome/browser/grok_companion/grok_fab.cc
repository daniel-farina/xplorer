// Copyright 2026 The Xplorer Authors.
// Use of this source code is governed by a BSD-style license.

#include "chrome/browser/grok_companion/grok_fab.h"

#include <set>
#include <string>

#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "chrome/browser/agent_gateway/grok_native.h"
#include "content/public/common/isolated_world_ids.h"
#include "base/task/sequenced_task_runner.h"
#include "base/time/time.h"
#include "base/values.h"
#include "chrome/browser/agent_gateway/agent_gateway.h"
#include "chrome/browser/grok_companion/grok_companion_util.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "url/gurl.h"

namespace grok_companion {
namespace {

constexpr int kMaxInjectAttempts = 40;

int GatewayPort() {
  if (auto* gw = agent_gateway::AgentGateway::GetInstance();
      gw && gw->port() > 0) {
    return gw->port();
  }
  return kCompanionPort;
}

bool IsGrokWebHost(const GURL& url) {
  return IsGrokToolbarOverlayHost(url);
}

bool IsFabHost(const GURL& url) {
  if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS())
    return false;
  if (url.host() == kCompanionHost &&
      url.EffectiveIntPort() == GatewayPort()) {
    return false;
  }
  if (IsGrokWebHost(url))
    return false;
  return true;
}

std::string JsonStringLiteral(const std::string& value) {
  std::string json;
  base::JSONWriter::Write(base::Value(value), &json);
  return json;
}

std::string ExtractGrokWebPendingId(const GURL& url) {
  if (!url.is_valid())
    return {};
  constexpr char kKey[] = "xplorer_grok=";
  const std::string query(url.query());
  size_t pos = query.find(kKey);
  if (pos != std::string::npos) {
    std::string id = query.substr(pos + sizeof(kKey) - 1);
    const size_t amp = id.find('&');
    if (amp != std::string::npos)
      id = id.substr(0, amp);
    return id;
  }
  const std::string ref(url.ref());
  pos = ref.find(kKey);
  if (pos == std::string::npos)
    return {};
  std::string id = ref.substr(pos + sizeof(kKey) - 1);
  const size_t amp = id.find('&');
  if (amp != std::string::npos)
    id = id.substr(0, amp);
  return id;
}

std::string BuildGrokWebNativeSubmitScript(const std::string& prompt,
                                           const std::string& id) {
  return base::StringPrintf(
      R"((function(){
  var p=%s;
  var id=%s;
  console.log('[xplorer] native inject grok-web id='+id+' prompt_len='+p.length);
  if(window.__xplorerNativeGrokSubmit){
    window.__xplorerNativeGrokSubmit(p,id);
  }else{
    window.__xplorerGrokWebNativeQueue=window.__xplorerGrokWebNativeQueue||[];
    window.__xplorerGrokWebNativeQueue.push({prompt:p,id:id});
    console.log('[xplorer] queued native grok-web (fab script not ready)');
  }
})();)",
      JsonStringLiteral(prompt).c_str(), JsonStringLiteral(id).c_str());
}

std::string BuildFabInjectScript() {
  const std::string gw =
      base::StringPrintf("http://%s:%d", kCompanionHost, GatewayPort());
  const std::string gw_json = JsonStringLiteral(gw);

  return base::StringPrintf(
      R"((function(){
  if(!document.documentElement)return;
  var GW=%s;
  var WRAP_ID='xplorer-grok-wrap',FAB_ID='xplorer-grok-fab',MENU_ID='xplorer-grok-menu',STYLE_ID='xplorer-grok-fab-style';
  if(window.__xplorerFabMounted&&document.getElementById(WRAP_ID)&&!getGrokWebPendingId())return;
  function clearNode(node){while(node&&node.firstChild)node.removeChild(node.firstChild);}
  function createXplorIcon(){
    var svg=document.createElementNS('http://www.w3.org/2000/svg','svg');
    svg.setAttribute('viewBox','0 0 32 32');
    svg.setAttribute('fill','none');
    svg.setAttribute('stroke','currentColor');
    svg.setAttribute('stroke-width','3.6');
    svg.setAttribute('stroke-linecap','round');
    svg.setAttribute('aria-hidden','true');
    svg.setAttribute('class','xfab-grok-icon');
    var path=document.createElementNS('http://www.w3.org/2000/svg','path');
    path.setAttribute('d','M9 9 L23 23 M23 9 L9 23');
    svg.appendChild(path);
    return svg;
  }
  var ICONS={
    sparkle:'M12 3l1.9 5.1L19 10l-5.1 1.9L12 17l-1.9-5.1L5 10l5.1-1.9z',
    summary:'M4 6h16M4 12h16M4 18h10',
    check:'M20 6L9 17l-5-5',
    explain:'M12 22a10 10 0 1 0 0-20 10 10 0 0 0 0 20zm0-6v-4m0-4h.01',
    build:'M14.7 6.3a4 4 0 0 0-5.4 5.3L3 18v3h3l6.4-6.3a4 4 0 0 0 5.3-5.4l-2.8 2.8-2-2 2.8-2.8z',
    edit:'M12 20h9M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4z',
    copy:'M8 8h12v12H8zM4 16V4h12',
    download:'M12 3v12m-5-5l5 5 5-5M4 21h16',
    settings:'M12 15a3 3 0 1 0 0-6 3 3 0 0 0 0 6zm7.4 0a1.6 1.6 0 0 0 .3 1.8l.1.1a2 2 0 1 1-2.8 2.8l-.1-.1a1.6 1.6 0 0 0-1.8-.3 1.6 1.6 0 0 0-1 1.5V21a2 2 0 1 1-4 0v-.1a1.6 1.6 0 0 0-1-1.5 1.6 1.6 0 0 0-1.8.3l-.1.1a2 2 0 1 1-2.8-2.8l.1-.1a1.6 1.6 0 0 0 .3-1.8 1.6 1.6 0 0 0-1.5-1H3a2 2 0 1 1 0-4h.1a1.6 1.6 0 0 0 1.5-1 1.6 1.6 0 0 0-.3-1.8l-.1-.1a2 2 0 1 1 2.8-2.8l.1.1a1.6 1.6 0 0 0 1.8.3H9a1.6 1.6 0 0 0 1-1.5V3a2 2 0 1 1 4 0v.1a1.6 1.6 0 0 0 1 1.5 1.6 1.6 0 0 0 1.8-.3l.1-.1a2 2 0 1 1 2.8 2.8l-.1.1a1.6 1.6 0 0 0-.3 1.8V9a1.6 1.6 0 0 0 1.5 1H21a2 2 0 1 1 0 4h-.1a1.6 1.6 0 0 0-1.5 1z',
    external:'M14 3h7v7M10 14L21 3M21 14v5a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h5'
  };
  function createStrokeIcon(name){
    var svg=document.createElementNS('http://www.w3.org/2000/svg','svg');
    svg.setAttribute('viewBox','0 0 24 24');
    svg.setAttribute('fill','none');
    svg.setAttribute('stroke','currentColor');
    svg.setAttribute('stroke-width','1.9');
    svg.setAttribute('stroke-linecap','round');
    svg.setAttribute('stroke-linejoin','round');
    svg.setAttribute('class','xfab-svg');
    svg.setAttribute('aria-hidden','true');
    var p=document.createElementNS('http://www.w3.org/2000/svg','path');
    p.setAttribute('d',ICONS[name]||ICONS.sparkle);
    svg.appendChild(p);
    return svg;
  }
  function appendSep(menu){
    var sep=document.createElement('div');
    sep.className='xfab-sep';
    menu.appendChild(sep);
  }
  function appendMenuItem(menu,action,icon,label,chevron){
    var btn=document.createElement('button');
    btn.type='button';
    btn.className='xfab-menu-item';
    btn.setAttribute('data-action',action);
    var ic=document.createElement('span');
    ic.className='xfab-menu-icon'+(action==='open'?' xfab-menu-grok-mark':'');
    ic.appendChild(createStrokeIcon(icon));
    btn.appendChild(ic);
    var lb=document.createElement('span');
    lb.className='xfab-menu-label';
    lb.textContent=label;
    btn.appendChild(lb);
    if(chevron){
      var ch=document.createElement('span');
      ch.className='xfab-menu-chevron';
      ch.textContent=chevron;
      btn.appendChild(ch);
    }
    menu.appendChild(btn);
    return btn;
  }
  function detectAppContext(){
    var href=location.href||'';
    var run=href.match(/\/run\/([^/?#]+)/);
    if(run&&run[1])return {id:run[1]};
    var m=href.match(/^https?:\/\/127\.0\.0\.1:(\d+)(?:\/|$|\?|#)/);
    if(!m)return null;
    var port=parseInt(m[1],10);
    if(!port||port===parseInt(String(new URL(GW).port||'9334'),10))return null;
    return {port:port};
  }
  function resolveAppFromContext(ctx,apps){
    if(!ctx||!apps)return null;
    if(ctx.id)return apps.find(function(a){return a.id===ctx.id;})||null;
    if(ctx.port)return apps.find(function(a){return a.runtime_port===ctx.port;})||null;
    return null;
  }
  function buildMenu(menu){
    clearNode(menu);
    var appCtx=detectAppContext();
    if(appCtx){
      appendMenuItem(menu,'openappbuilder','build','Open in builder');
      appendMenuItem(menu,'modifyapp','edit','Modify app');
      appendMenuItem(menu,'renameapp','edit','Rename app');
      appendMenuItem(menu,'duplicateapp','copy','Duplicate app');
      appendMenuItem(menu,'shareapp','copy','Copy app link');
      appendMenuItem(menu,'copybuilderlink','copy','Copy builder link');
      appendMenuItem(menu,'exportapp','download','Export app');
      appendSep(menu);
    }
    appendMenuItem(menu,'analyze','sparkle','Analyze with Xplor AI');
    appendMenuItem(menu,'summarize','summary','Summarize this','\u203a');
    appendMenuItem(menu,'factcheck','check','Is this true?');
    appendMenuItem(menu,'explain','explain','Explain this');
    appendSep(menu);
    appendMenuItem(menu,'buildapp','build','Build app from page');
    appendMenuItem(menu,'open','external','Open in Grok Web');
    appendMenuItem(menu,'settings','settings','Xplor settings');
  }
  function buildFabButton(fab){
    if(fab.querySelector('.xfab-grok-icon'))return;
    clearNode(fab);
    fab.appendChild(createXplorIcon());
    var label=document.createElement('span');
    label.className='xfab-label';
    label.textContent='Xplor';
    fab.appendChild(label);
  }
  var css='#xplorer-grok-wrap{position:fixed;bottom:20px;right:20px;z-index:2147483646;display:flex;flex-direction:column;align-items:flex-end;gap:0;font:13.5px/1.4 -apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif;-webkit-font-smoothing:antialiased}'
    +'#xplorer-grok-wrap::before{content:"";position:absolute;left:0;right:0;bottom:100%%;height:12px}'
    +'#xplorer-grok-menu{display:none;flex-direction:column;min-width:236px;margin-bottom:10px;padding:6px;background:rgba(255,255,255,.88);-webkit-backdrop-filter:saturate(180%%) blur(22px);backdrop-filter:saturate(180%%) blur(22px);border:1px solid rgba(14,16,21,.1);border-radius:16px;box-shadow:0 16px 40px rgba(14,16,21,.16),0 2px 6px rgba(14,16,21,.06),inset 0 1px 0 rgba(255,255,255,.8);overflow:hidden}'
    +'#xplorer-grok-menu.open{display:flex;animation:xfabPop .16s cubic-bezier(.2,.85,.25,1)}'
    +'@keyframes xfabPop{from{opacity:0;transform:translateY(6px) scale(.97)}to{opacity:1;transform:translateY(0) scale(1)}}'
    +'.xfab-sep{height:1px;margin:4px 8px;background:rgba(14,16,21,.08)}'
    +'.xfab-menu-item{display:flex;align-items:center;gap:10px;width:100%%;border:none;background:transparent;padding:9px 11px;text-align:left;font:500 13.5px/1.3 -apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif;color:#0e1015;cursor:pointer;border-radius:10px;transition:background .12s,color .12s}'
    +'.xfab-menu-item:hover{background:rgba(14,16,21,.06)}'
    +'.xfab-menu-item:disabled{opacity:.5;cursor:wait}'
    +'.xfab-menu-icon{display:inline-flex;align-items:center;justify-content:center;width:18px;height:18px;color:#5e6370;flex-shrink:0}'
    +'.xfab-svg{width:15px;height:15px;display:block}'
    +'.xfab-menu-item:hover .xfab-menu-icon{color:#0284c7}'
    +'.xfab-menu-grok-mark{color:#0e1015}'
    +'.xfab-menu-label{flex:1}'
    +'.xfab-menu-chevron{color:#8c919e;font-size:14px}'
    +'#xplorer-grok-fab{display:inline-flex;align-items:center;gap:0;border:1px solid rgba(14,16,21,.14);border-radius:999px;background:rgba(255,255,255,.86);-webkit-backdrop-filter:saturate(180%%) blur(18px);backdrop-filter:saturate(180%%) blur(18px);color:#0e1015;padding:8px;opacity:.82;font:600 13px/1 -apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif;cursor:pointer;box-shadow:0 4px 16px rgba(14,16,21,.14),inset 0 1px 0 rgba(255,255,255,.85);transition:transform .15s,box-shadow .15s,background .15s,border-color .15s,opacity .15s,padding .16s,gap .16s}'
    +'#xplorer-grok-wrap:hover #xplorer-grok-fab,#xplorer-grok-fab:focus-visible{opacity:1;gap:7px;padding:8px 13px 8px 10px;background:rgba(255,255,255,.96);border-color:rgba(14,16,21,.22);transform:translateY(-1px);box-shadow:0 8px 24px rgba(14,16,21,.18),inset 0 1px 0 rgba(255,255,255,.9)}'
    +'#xplorer-grok-fab:disabled{opacity:.65;cursor:wait;transform:none}'
    +'.xfab-grok-icon{width:15px;height:15px;display:block;flex-shrink:0}'
    +'.xfab-label{max-width:0;overflow:hidden;white-space:nowrap;transition:max-width .16s ease}'
    +'#xplorer-grok-wrap:hover .xfab-label,#xplorer-grok-fab:focus-visible .xfab-label{max-width:48px}'
    +'@media (prefers-color-scheme:dark){'
    +'#xplorer-grok-fab{background:rgba(18,18,22,.82);color:#f4f4f6;border-color:rgba(255,255,255,.14);box-shadow:0 6px 20px rgba(0,0,0,.5),inset 0 1px 0 rgba(255,255,255,.08)}'
    +'#xplorer-grok-wrap:hover #xplorer-grok-fab,#xplorer-grok-fab:focus-visible{background:rgba(26,26,32,.94);border-color:rgba(255,255,255,.24);box-shadow:0 10px 28px rgba(0,0,0,.6),inset 0 1px 0 rgba(255,255,255,.12)}'
    +'#xplorer-grok-menu{background:rgba(18,18,22,.88);border-color:rgba(255,255,255,.12);box-shadow:0 20px 50px rgba(0,0,0,.6),inset 0 1px 0 rgba(255,255,255,.07)}'
    +'.xfab-sep{background:rgba(255,255,255,.09)}'
    +'.xfab-menu-item{color:#f4f4f6}'
    +'.xfab-menu-item:hover{background:rgba(255,255,255,.08)}'
    +'.xfab-menu-icon{color:#9a9ba6}'
    +'.xfab-menu-item:hover .xfab-menu-icon{color:#38bdf8}'
    +'.xfab-menu-chevron{color:#686975}'
    +'.xfab-menu-grok-mark{color:#f4f4f6}'
    +'}'
    +'#xplorer-peek-backdrop{position:fixed;inset:0;z-index:2147483647;background:rgba(10,12,18,.52);-webkit-backdrop-filter:blur(10px);backdrop-filter:blur(10px);display:flex;align-items:center;justify-content:center;padding:24px;animation:xpeekFade .15s ease}'
    +'@keyframes xpeekFade{from{opacity:0}to{opacity:1}}'
    +'#xplorer-peek-card{width:min(1040px,88vw);height:min(760px,84vh);display:flex;flex-direction:column;border-radius:18px;overflow:hidden;background:#ffffff;border:1px solid rgba(14,16,21,.16);box-shadow:0 28px 72px rgba(0,0,0,.38);font:13px/1.4 -apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif}'
    +'#xplorer-peek-bar{display:flex;align-items:center;gap:8px;padding:10px 14px;background:rgba(246,247,250,.95);border-bottom:1px solid rgba(14,16,21,.08);color:#0e1015}'
    +'#xplorer-peek-host{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-weight:600;font-size:13px}'
    +'.xpeek-btn{border:1px solid rgba(14,16,21,.12);background:rgba(255,255,255,.9);color:#0e1015;border-radius:8px;padding:5px 10px;font:500 12px/1.2 -apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif;cursor:pointer;transition:background .12s}'
    +'.xpeek-btn:hover{background:rgba(14,16,21,.06)}'
    +'.xpeek-btn-primary{background:#0e1015;color:#ffffff;border-color:#0e1015}'
    +'.xpeek-btn-primary:hover{background:#232630}'
    +'#xplorer-peek-frame-wrap{position:relative;flex:1;background:#ffffff}'
    +'#xplorer-peek-frame{width:100%%;height:100%%;border:0;display:block;background:#ffffff}'
    +'#xplorer-peek-hint{position:absolute;bottom:10px;right:12px;font-size:11.5px;padding:5px 9px;border-radius:8px;background:rgba(14,16,21,.72);color:#fff;pointer-events:none;opacity:.82}'
    +'@media (prefers-color-scheme:dark){'
    +'#xplorer-peek-card{background:#121318;border-color:rgba(255,255,255,.14)}'
    +'#xplorer-peek-bar{background:rgba(22,23,30,.96);border-color:rgba(255,255,255,.1);color:#f4f4f6}'
    +'.xpeek-btn{background:rgba(255,255,255,.08);border-color:rgba(255,255,255,.14);color:#f4f4f6}'
    +'.xpeek-btn:hover{background:rgba(255,255,255,.16)}'
    +'.xpeek-btn-primary{background:#f4f4f6;color:#0e1015;border-color:#f4f4f6}'
    +'.xpeek-btn-primary:hover{background:#ffffff}'
    +'}';
  var state=window.__xplorerGrokFabState||(window.__xplorerGrokFabState={busy:false,pageData:null});
  function xlog(){
    try{console.log.apply(console,['[xplorer-fab]'].concat(Array.prototype.slice.call(arguments)));}catch(e){}
  }
  function extractPage(){
    var kill='script,style,noscript,svg,nav,footer,aside,iframe,#xplorer-grok-bar,#xplorer-grok-wrap,#xplorer-grok-fab,#xplorer-grok-menu,[data-xplorer-hud]';
    var selText=(window.getSelection&&window.getSelection().toString()||'').replace(/\s+/g,' ').trim();
    if(selText.length>80){
      xlog('extract: user selection',selText.length,'chars');
      if(selText.length>50000)selText=selText.slice(0,50000)+'\n\n[truncated]';
      return {title:document.title||'',url:location.href,text:selText,source:'selection'};
    }
    var text='';
    try{
      var root=document.querySelector('main,article,[role=main]')||document.body;
      if(root&&window.getSelection&&document.createRange){
        var range=document.createRange();
        range.selectNodeContents(root);
        var sel=window.getSelection();
        sel.removeAllRanges();
        sel.addRange(range);
        text=(sel.toString()||'').replace(/\n{3,}/g,'\n\n').trim();
        sel.removeAllRanges();
      }
    }catch(e){xlog('select-all failed',e);}
    if(!text){
      var doc=document.cloneNode(true);
      doc.querySelectorAll(kill).forEach(function(n){n.remove();});
      var main=doc.querySelector('main,article,[role=main]')||doc.body;
      text=(main?main.innerText:'').replace(/\n{3,}/g,'\n\n').trim();
      xlog('extract: clone fallback',text.length,'chars');
    }else{
      xlog('extract: select-all',text.length,'chars');
    }
    if(text.length>50000)text=text.slice(0,50000)+'\n\n[truncated]';
    return {title:document.title||'',url:location.href,text:text,source:text?'select-all':'empty'};
  }
  function isGrokWebPage(){
    var host=(location.hostname||'').toLowerCase();
    return host.indexOf('grok.com')>=0||host.indexOf('grokipedia.com')>=0||
      host==='x.com'||host.endsWith('.x.com')||
      host==='twitter.com'||host.endsWith('.twitter.com');
  }
  function ensureFab(){
    if(!document.documentElement)return;
    if(isGrokWebPage())return;
    var style=document.getElementById(STYLE_ID);
    if(!style){
      style=document.createElement('style');
      style.id=STYLE_ID;
      document.documentElement.appendChild(style);
    }
    style.textContent=css;
    var wrap=document.getElementById(WRAP_ID);
    if(!wrap){
      wrap=document.createElement('div');
      wrap.id=WRAP_ID;
      document.documentElement.appendChild(wrap);
    }else if(wrap.parentNode!==document.documentElement){
      document.documentElement.appendChild(wrap);
    }
    var menu=document.getElementById(MENU_ID);
    if(!menu){
      menu=document.createElement('div');
      menu.id=MENU_ID;
      wrap.appendChild(menu);
    }
    var fab=document.getElementById(FAB_ID);
    if(!fab){
      fab=document.createElement('button');
      fab.id=FAB_ID;
      fab.type='button';
      wrap.appendChild(fab);
    }else if(fab.parentNode!==wrap){
      wrap.appendChild(fab);
    }
    if(menu.dataset.version!=='16'){
      menu.dataset.version='16';
      buildMenu(menu);
      fab.dataset.wired='';
    }
    fab.title='Ask Xplor about this page';
    fab.setAttribute('aria-label','Ask Xplor about this page');
    buildFabButton(fab);
    var oldPanel=document.getElementById('xplorer-grok-panel');
    if(oldPanel)oldPanel.remove();
    if(fab.dataset.wired==='16')return;
    fab.dataset.wired='16';
    function setBusy(on){
      state.busy=on;
      fab.disabled=on;
      menu.querySelectorAll('.xfab-menu-item').forEach(function(btn){btn.disabled=on;});
    }
    function toggleMenu(open){
      if(open===undefined)open=!menu.classList.contains('open');
      if(open)buildMenu(menu);
      menu.classList.toggle('open',open);
    }
    function runGrokWeb(action){
      if(state.busy)return;
      toggleMenu(false);
      if(action==='open'){
        setBusy(true);
        window.open('https://grok.com/','_blank');
        setBusy(false);
        return;
      }
      state.pageData=extractPage();
      if(action==='renameapp'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          if(!app)throw new Error('App not found');
          var next=window.prompt('Rename app',app.name||'App');
          if(!next||!next.trim())return Promise.resolve();
          return fetch(GW+'/api/apps/'+encodeURIComponent(app.id)+'/rename',{
            method:'POST',
            headers:{'Content-Type':'application/json'},
            body:JSON.stringify({name:next.trim()})
          }).then(function(r){return r.json().then(function(j){
            if(!r.ok)throw new Error(j.error||'rename failed');
            document.title=next.trim();
          });});
        }).catch(function(e){
          if(e&&e.message)alert('Rename failed: '+e.message);
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='copybuilderlink'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          if(!app)throw new Error('App not found');
          var link=GW+'/app?id='+encodeURIComponent(app.id);
          if(navigator.clipboard&&navigator.clipboard.writeText){
            return navigator.clipboard.writeText(link).then(function(){
              alert('Builder link copied');
            });
          }
          window.prompt('Copy builder link:',link);
        }).catch(function(e){
          alert('Copy failed: '+(e.message||e));
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='shareapp'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          var link=(app&&(app.runtime_url||app.open_url))||location.href;
          if(navigator.clipboard&&navigator.clipboard.writeText){
            return navigator.clipboard.writeText(link).then(function(){
              alert('App link copied');
            });
          }
          window.prompt('Copy app link:',link);
        }).catch(function(e){
          alert('Share failed: '+(e.message||e));
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='modifyapp'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        var prompt=window.prompt('What should Xplor change in this app?','');
        if(!prompt||!prompt.trim())return;
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          if(!app)throw new Error('App not found');
          window.open(GW+'/app?id='+encodeURIComponent(app.id)+'&prompt='+encodeURIComponent(prompt.trim()),'_blank');
        }).catch(function(e){
          alert('Modify failed: '+(e.message||e));
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='duplicateapp'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          if(!app)throw new Error('App not found');
          return fetch(GW+'/api/apps/'+encodeURIComponent(app.id)+'/duplicate',{
            method:'POST',
            headers:{'Content-Type':'application/json'},
            body:'{}'
          }).then(function(r){return r.json().then(function(j){
            if(!r.ok)throw new Error(j.error||'duplicate failed');
            if(j.app&&j.app.id)window.open(GW+'/app?id='+encodeURIComponent(j.app.id),'_blank');
          });});
        }).catch(function(e){
          alert('Duplicate failed: '+(e.message||e));
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='openappbuilder'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          if(!app)throw new Error('App not found');
          window.open(GW+'/app?id='+encodeURIComponent(app.id),'_blank');
        }).catch(function(e){
          alert('Open builder failed: '+(e.message||e));
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='exportapp'){
        var ctx=detectAppContext();
        if(!ctx){
          alert('Not viewing an Xplor app.');
          return;
        }
        setBusy(true);
        fetch(GW+'/api/apps').then(function(r){return r.json();}).then(function(d){
          if(d.error)throw new Error(d.error);
          var app=resolveAppFromContext(ctx,d.apps||[]);
          if(!app||!app.exportable)throw new Error('App not exportable');
          return fetch(GW+'/api/apps/'+encodeURIComponent(app.id)+'/export').then(function(r){
            if(!r.ok)return r.json().then(function(e){throw new Error(e.error||'export failed');});
            return r.blob().then(function(blob){
              var slug=(app.name||'app').replace(/[^\w.-]+/g,'_').slice(0,48);
              var a=document.createElement('a');
              a.href=URL.createObjectURL(blob);
              a.download=slug+'.zip';
              a.click();
              URL.revokeObjectURL(a.href);
            });
          });
        }).catch(function(e){
          alert('Export failed: '+(e.message||e));
        }).finally(function(){setBusy(false);});
        return;
      }
      if(action==='settings'){
        window.open(GW+'/settings','_blank');
        return;
      }
      if(action==='buildapp'){
        var title=(state.pageData.title||'Page app').slice(0,60);
        var url=state.pageData.url||location.href||'';
        var snippet=(state.pageData.text||'').slice(0,1200);
        var qs='from_url='+encodeURIComponent(url)+'&from_title='+encodeURIComponent(title);
        if(snippet)qs+='&from_text='+encodeURIComponent(snippet);
        window.open(GW+'/apps/new?'+qs,'_blank');
        return;
      }
      if(!state.pageData.text){
        alert('No readable text on this page.');
        return;
      }
      setBusy(true);
      xlog('grok web',action,state.pageData.source,state.pageData.text.length);
      var payload={
        url:state.pageData.url,
        title:state.pageData.title,
        text:state.pageData.text,
        action:action||'summarize'
      };
      fetch(GW+'/api/page/grok-web',{
        method:'POST',
        headers:{'Content-Type':'application/json'},
        body:JSON.stringify(payload)
      }).then(function(r){return r.json();}).then(function(d){
        if(d.error)throw new Error(d.error);
        if(d.grok_url)window.open(d.grok_url,'_blank');
        else throw new Error('missing grok_url');
      }).catch(function(e){
        alert('Grok Web failed: '+(e.message||e));
      }).finally(function(){setBusy(false);});
    }
    fab.onclick=function(e){
      e.stopPropagation();
      toggleMenu();
    };
    // Delegate on the stable menu container: buildMenu() clears+recreates the
    // items on every open, so per-button handlers wired once here never fire.
    menu.onclick=function(e){
      var btn=e.target&&e.target.closest?e.target.closest('[data-action]'):null;
      if(!btn||!menu.contains(btn))return;
      e.stopPropagation();
      runGrokWeb(btn.getAttribute('data-action'));
    };
    if(!window.__xplorerGrokMenuClose){
      window.__xplorerGrokMenuClose=true;
      document.addEventListener('click',function(){toggleMenu(false);});
      wrap.addEventListener('click',function(e){e.stopPropagation();});
    }
  }
  function getGrokWebPendingId(){
    var id=new URLSearchParams(location.search).get('xplorer_grok');
    if(id)return id;
    id=new URLSearchParams(location.search).get('xbrowser_grok');
    if(id)return id;
    var m=(location.hash||'').match(/xplorer_grok=([^&]+)/);
    if(m)return decodeURIComponent(m[1]);
    m=(location.hash||'').match(/xbrowser_grok=([^&]+)/);
    return m?decodeURIComponent(m[1]):null;
  }
  function clearGrokWebPendingId(){
    try{
      var u=new URL(location.href);
      u.searchParams.delete('xplorer_grok');
      u.searchParams.delete('xbrowser_grok');
      u.hash=(u.hash||'').replace(/xplorer_grok=[^&]+&?/,'').replace(/xbrowser_grok=[^&]+&?/,'').replace(/&$/,'');
      history.replaceState(null,'',u.pathname+u.search+u.hash);
    }catch(e){}
  }
  function submitGrokWebPrompt(prompt,onSuccess){
    xlog('submitGrokWebPrompt start, chars=',prompt.length);
    var submitted=false;
    function visible(el){
      if(!el)return false;
      var r=el.getBoundingClientRect();
      return r.width>0&&r.height>0;
    }
    function setValue(el,value){
      try{
        el.focus();
        if(el.isContentEditable||el.getAttribute('contenteditable')==='true'||
           el.getAttribute('role')==='textbox'){
          el.textContent='';
          var sel=window.getSelection();
          var range=document.createRange();
          range.selectNodeContents(el);
          range.collapse(true);
          sel.removeAllRanges();
          sel.addRange(range);
          if(document.execCommand('insertText',false,value)){
            el.dispatchEvent(new InputEvent('input',{bubbles:true,inputType:'insertText',data:value}));
            return true;
          }
          el.textContent=value;
          el.dispatchEvent(new InputEvent('beforeinput',{bubbles:true,cancelable:true,inputType:'insertText',data:value}));
          el.dispatchEvent(new InputEvent('input',{bubbles:true,inputType:'insertText',data:value}));
          return true;
        }
        if(el.tagName==='TEXTAREA'||el.tagName==='INPUT'){
          var proto=el.tagName==='TEXTAREA'?HTMLTextAreaElement.prototype:HTMLInputElement.prototype;
          var desc=Object.getOwnPropertyDescriptor(proto,'value');
          if(desc&&desc.set)desc.set.call(el,value);
          else el.value=value;
          el.dispatchEvent(new Event('input',{bubbles:true}));
          el.dispatchEvent(new Event('change',{bubbles:true}));
          return true;
        }
      }catch(e){}
      return false;
    }
    function findComposer(){
      var selectors=[
        'textarea[placeholder*="What do you want" i]',
        'textarea[placeholder*="Ask" i]','textarea[placeholder*="Grok" i]',
        'textarea[placeholder*="know" i]',
        'textarea[aria-label*="Ask" i]','textarea[aria-label*="Message" i]',
        'div[contenteditable="true"][role="textbox"]','div[contenteditable="true"]',
        '[role="textbox"][contenteditable="true"]',
        'textarea:not([disabled]):not([aria-hidden="true"])',
        'textarea','[contenteditable="true"]'
      ];
      for(var i=0;i<selectors.length;i++){
        var nodes=document.querySelectorAll(selectors[i]);
        for(var j=nodes.length-1;j>=0;j--){
          if(visible(nodes[j]))return nodes[j];
        }
      }
      return null;
    }
    function findSendButton(){
      var selectors=[
        'button[aria-label*="Send" i]','button[aria-label*="Submit" i]',
        'button[data-testid*="send" i]','button[type="submit"]'
      ];
      for(var i=0;i<selectors.length;i++){
        var btn=document.querySelector(selectors[i]);
        if(btn&&!btn.disabled&&visible(btn))return btn;
      }
      var buttons=document.querySelectorAll('button');
      for(var k=buttons.length-1;k>=0;k--){
        var b=buttons[k];
        if(b.disabled||!visible(b))continue;
        var label=(b.getAttribute('aria-label')||b.textContent||'').toLowerCase();
        if(label.indexOf('send')>=0||label.indexOf('submit')>=0)return b;
      }
      return null;
    }
    function clickSend(el){
      var btn=findSendButton();
      if(btn&&!btn.disabled){btn.click();return true;}
      if(el){
        var ev={bubbles:true,cancelable:true,key:'Enter',code:'Enter',keyCode:13,which:13};
        el.dispatchEvent(new KeyboardEvent('keydown',ev));
        el.dispatchEvent(new KeyboardEvent('keypress',ev));
        el.dispatchEvent(new KeyboardEvent('keyup',ev));
      }
      return false;
    }
    var composerFilled=false;
    function tryOnce(){
      if(submitted)return true;
      var el=findComposer();
      if(!el){
        xlog('submit: composer not found');
        return false;
      }
      if(!composerFilled){
        var ok=setValue(el,prompt);
        composerFilled=true;
        xlog('submit: filled composer',ok,el.tagName,el.getAttribute&&el.getAttribute('role'));
      }
      var btn=findSendButton();
      if(btn&&!btn.disabled){
        xlog('submit: clicking send');
        btn.click();
        submitted=true;
        if(onSuccess)onSuccess();
        return true;
      }
      if(composerFilled){
        xlog('submit: trying enter key');
        clickSend(el);
      }
      return false;
    }
    var attempts=0;
    function tick(){
      if(submitted)return;
      tryOnce();
      if(submitted)return;
      if(++attempts>90)return;
      setTimeout(tick,400);
    }
    tick();
    if(!window.__xplorerGrokSubmitWatch){
      window.__xplorerGrokSubmitWatch=true;
      new MutationObserver(function(){if(!submitted)tryOnce();})
        .observe(document.documentElement,{childList:true,subtree:true});
    }
  }
  window.__xplorerNativeGrokSubmit=function(prompt,id){
    xlog('nativeGrokSubmit id='+id+' len='+prompt.length);
    if(window.__xplorerGrokConsuming===id||window.__xplorerGrokWebSubmitDone===id)return;
    window.__xplorerGrokConsuming=id;
    submitGrokWebPrompt(prompt,function(){
      xlog('grok-web submit done id='+id);
      window.__xplorerGrokWebSubmitDone=id;
      fetch(GW+'/api/page/grok-web/consumed?id='+encodeURIComponent(id),{method:'POST'})
        .then(function(){xlog('consumed ok');})
        .catch(function(e){xlog('consumed fetch failed',e);});
      clearGrokWebPendingId();
      window.__xplorerGrokConsuming='';
    });
  };
  if(window.__xplorerGrokWebNativeQueue){
    window.__xplorerGrokWebNativeQueue.forEach(function(q){
      window.__xplorerNativeGrokSubmit(q.prompt,q.id);
    });
    window.__xplorerGrokWebNativeQueue=[];
  }
  function tryConsumeGrokWebPending(){
    var host=location.hostname||'';
    if(host.indexOf('grok.com')<0&&host.indexOf('.grok.com')<0)return;
    var id=getGrokWebPendingId();
    if(!id)return;
    if(window.__xplorerGrokConsuming===id||window.__xplorerGrokWebSubmitDone===id)return;
    xlog('fetch fallback pending id='+id);
    window.__xplorerGrokConsuming=id;
    fetch(GW+'/api/page/grok-web/pending?id='+encodeURIComponent(id))
      .then(function(r){return r.json();})
      .then(function(d){
        if(!d.prompt){
          xlog('fetch fallback: no prompt',d);
          window.__xplorerGrokConsuming='';
          return;
        }
        submitGrokWebPrompt(d.prompt,function(){
          window.__xplorerGrokWebSubmitDone=id;
          fetch(GW+'/api/page/grok-web/consumed?id='+encodeURIComponent(id),{method:'POST'});
          clearGrokWebPendingId();
          window.__xplorerGrokConsuming='';
        });
      }).catch(function(e){
        xlog('fetch fallback failed',e);
        window.__xplorerGrokConsuming='';
      });
  }
  function fabNeedsMount(){
    if(isGrokWebPage())return false;
    var wrap=document.getElementById(WRAP_ID);
    return !wrap||wrap.parentNode!==document.documentElement;
  }
  ensureFab();
  window.__xplorerFabMounted=true;
  tryConsumeGrokWebPending();
  if((location.hostname||'').indexOf('grok.com')>=0&&!window.__xplorerGrokConsumeWatch){
    window.__xplorerGrokConsumeWatch=true;
    var consumeAttempts=0;
    var consumeTimer=setInterval(function(){
      if(window.__xplorerGrokWebSubmitDone||!getGrokWebPendingId()){
        clearInterval(consumeTimer);
        return;
      }
      if(++consumeAttempts>24){
        clearInterval(consumeTimer);
        return;
      }
      tryConsumeGrokWebPending();
    },2500);
  }
  if(!window.__xplorerGrokFabWatch&&!isGrokWebPage()){
    window.__xplorerGrokFabWatch=true;
    new MutationObserver(function(){
      if(fabNeedsMount()) ensureFab();
    }).observe(document.documentElement,{childList:true});
  }
  if(!window.__xplorerPeekWired){
    window.__xplorerPeekWired=true;
    function closePeek(){
      var el=document.getElementById('xplorer-peek-backdrop');
      if(el)el.remove();
    }
    function openPeek(href){
      closePeek();
      var parsed;
      try{parsed=new URL(href,location.href);}catch(e){return;}
      if(parsed.protocol!=='http:'&&parsed.protocol!=='https:')return;
      var bd=document.createElement('div');
      bd.id='xplorer-peek-backdrop';
      bd.setAttribute('role','dialog');
      bd.setAttribute('aria-modal','true');
      var card=document.createElement('div');
      card.id='xplorer-peek-card';
      var bar=document.createElement('div');
      bar.id='xplorer-peek-bar';
      var host=document.createElement('span');
      host.id='xplorer-peek-host';
      host.textContent=parsed.hostname+parsed.pathname;
      host.title=parsed.href;
      var openBtn=document.createElement('button');
      openBtn.type='button';
      openBtn.className='xpeek-btn xpeek-btn-primary';
      openBtn.textContent='Open in Tab';
      openBtn.onclick=function(){window.open(parsed.href,'_blank','noopener');closePeek();};
      var copyBtn=document.createElement('button');
      copyBtn.type='button';
      copyBtn.className='xpeek-btn';
      copyBtn.textContent='Copy Link';
      copyBtn.onclick=function(){
        if(navigator.clipboard&&navigator.clipboard.writeText){
          navigator.clipboard.writeText(parsed.href).then(function(){copyBtn.textContent='Copied';});
        }
      };
      var closeBtn=document.createElement('button');
      closeBtn.type='button';
      closeBtn.className='xpeek-btn';
      closeBtn.textContent='Close';
      closeBtn.onclick=closePeek;
      bar.appendChild(host);
      bar.appendChild(copyBtn);
      bar.appendChild(openBtn);
      bar.appendChild(closeBtn);
      var fwrap=document.createElement('div');
      fwrap.id='xplorer-peek-frame-wrap';
      var iframe=document.createElement('iframe');
      iframe.id='xplorer-peek-frame';
      iframe.src=parsed.href;
      iframe.setAttribute('referrerpolicy','no-referrer-when-downgrade');
      var hint=document.createElement('div');
      hint.id='xplorer-peek-hint';
      hint.textContent='Peek \u00b7 Esc to close (if blank, click Open in Tab)';
      fwrap.appendChild(iframe);
      fwrap.appendChild(hint);
      card.appendChild(bar);
      card.appendChild(fwrap);
      bd.appendChild(card);
      bd.addEventListener('click',function(ev){if(ev.target===bd)closePeek();});
      document.documentElement.appendChild(bd);
    }
    document.addEventListener('click',function(e){
      if(!e.shiftKey||e.metaKey||e.ctrlKey||e.altKey||e.button!==0)return;
      var t=e.target;
      if(!t||!t.closest)return;
      if(t.closest('#xplorer-peek-backdrop,#xplorer-grok-wrap,input,textarea,[contenteditable="true"]'))return;
      var a=t.closest('a[href]');
      if(!a)return;
      var href=a.getAttribute('href')||'';
      if(!href||href[0]==='#'||href.indexOf('javascript:')===0)return;
      var resolved;
      try{resolved=new URL(href,location.href);}catch(err){return;}
      if(resolved.protocol!=='http:'&&resolved.protocol!=='https:')return;
      e.preventDefault();
      e.stopPropagation();
      openPeek(resolved.href);
    },true);
    document.addEventListener('keydown',function(e){
      if(e.key==='Escape'&&document.getElementById('xplorer-peek-backdrop')){
        closePeek();
      }
    },true);
  }
})();)",
      gw_json.c_str());
}

class GrokFabInjector : public content::WebContentsObserver,
                        public content::WebContentsUserData<GrokFabInjector> {
 public:
  ~GrokFabInjector() override = default;

  static void Attach(content::WebContents* contents) {
    if (!contents)
      return;
    Profile* profile =
        Profile::FromBrowserContext(contents->GetBrowserContext());
    if (!profile || !profile->IsRegularProfile())
      return;
    if (!FromWebContents(contents))
      CreateForWebContents(contents);
  }

  void RefreshInjection() {
    RedirectLegacyNewTabIfNeeded(web_contents());
    ScheduleInject();
  }

  void DidFinishNavigation(
      content::NavigationHandle* navigation_handle) override {
    if (!navigation_handle->IsInPrimaryMainFrame() ||
        !navigation_handle->HasCommitted() ||
        navigation_handle->IsErrorPage()) {
      return;
    }
    const GURL& url = navigation_handle->GetURL();
    if (IsLegacyChromeNewTab(url)) {
      RedirectLegacyNewTabIfNeeded(web_contents());
      return;
    }
    if (!ExtractGrokWebPendingId(url).empty())
      ScheduleGrokWebSubmitBurst();
    if (!IsFabHost(url))
      return;
    ScheduleInject();
  }

  void DocumentOnLoadCompletedInPrimaryMainFrame() override {
    ScheduleInject();
    MaybeScheduleGrokWebBurst();
  }

  void DidStopLoading() override {
    ScheduleInject();
    MaybeScheduleGrokWebBurst();
  }

 private:
  friend class content::WebContentsUserData<GrokFabInjector>;

  explicit GrokFabInjector(content::WebContents* contents)
      : content::WebContentsObserver(contents),
        content::WebContentsUserData<GrokFabInjector>(*contents) {
    RedirectLegacyNewTabIfNeeded(contents);
    ScheduleInject();
  }

  bool ShouldInject(content::WebContents* contents) const {
    if (!contents)
      return false;
    const GURL committed = contents->GetLastCommittedURL();
    const GURL visible = contents->GetVisibleURL();
    if (IsGrokWebHost(committed) || IsGrokWebHost(visible)) {
      return !ExtractGrokWebPendingId(committed).empty() ||
             !ExtractGrokWebPendingId(visible).empty();
    }
    if (IsFabHost(committed))
      return true;
    return IsFabHost(visible);
  }

  void ScheduleInject() {
    if (!ShouldInject(web_contents()))
      return;
    inject_attempts_ = 0;
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&GrokFabInjector::MaybeInject,
                                  weak_factory_.GetWeakPtr()));
  }

  void MaybeScheduleGrokWebBurst() {
    content::WebContents* contents = web_contents();
    if (!contents)
      return;
    const GURL url = contents->GetLastCommittedURL();
    if (url.host().find("grok.com") == std::string::npos)
      return;
    if (url.query().find("xplorer_grok") == std::string::npos &&
        url.ref().find("xplorer_grok") == std::string::npos) {
      return;
    }
    ScheduleGrokWebSubmitBurst();
  }

  void ScheduleGrokWebSubmitBurst() {
    static constexpr int kBurstDelaysMs[] = {500,  1500, 3000, 5000,
                                             8000, 12000, 20000};
    for (int delay_ms : kBurstDelaysMs) {
      base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
          FROM_HERE,
          base::BindOnce(&GrokFabInjector::BurstGrokWebSubmit,
                         weak_factory_.GetWeakPtr()),
          base::Milliseconds(delay_ms));
    }
  }

  void BurstGrokWebSubmit() {
    MaybeInject();
    MaybeInjectGrokWebSubmit();
  }

  void MaybeInject() {
    content::WebContents* contents = web_contents();
    if (!contents || !ShouldInject(contents))
      return;

    content::RenderFrameHost* frame = contents->GetPrimaryMainFrame();
    if (!frame || !frame->IsRenderFrameLive()) {
      RetryInject();
      return;
    }

    frame->ExecuteJavaScriptInIsolatedWorld(
        base::UTF8ToUTF16(BuildFabInjectScript()),
        base::BindOnce(&GrokFabInjector::OnInjected,
                       weak_factory_.GetWeakPtr()),
        ISOLATED_WORLD_ID_CHROME_INTERNAL);
  }

  void OnInjected(base::Value) {
    inject_attempts_ = 0;
    MaybeInjectGrokWebSubmit();
  }

  void MaybeInjectGrokWebSubmit() {
    content::WebContents* contents = web_contents();
    if (!contents)
      return;
    const GURL url = contents->GetLastCommittedURL();
    if (url.host().find("grok.com") == std::string::npos)
      return;
    const std::string id = ExtractGrokWebPendingId(url);
    if (id.empty() || grok_web_done_ids_.count(id))
      return;

    const std::string prompt = agent_gateway::GetGrokWebPendingPrompt(id);
    if (prompt.empty()) {
      LOG(WARNING) << "[grok-web] no pending prompt for id=" << id;
      return;
    }

    content::RenderFrameHost* frame = contents->GetPrimaryMainFrame();
    if (!frame || !frame->IsRenderFrameLive()) {
      RetryGrokWebSubmit();
      return;
    }

    LOG(INFO) << "[grok-web] injecting submit id=" << id
              << " prompt_chars=" << prompt.size();
    frame->ExecuteJavaScriptInIsolatedWorld(
        base::UTF8ToUTF16(BuildGrokWebNativeSubmitScript(prompt, id)),
        base::BindOnce(&GrokFabInjector::OnGrokWebSubmitInjected,
                       weak_factory_.GetWeakPtr(), id),
        ISOLATED_WORLD_ID_CHROME_INTERNAL);
  }

  void OnGrokWebSubmitInjected(const std::string& id, base::Value) {
    grok_web_submit_attempts_ = 0;
    CheckGrokWebSubmitDone(id, 0);
  }

  void CheckGrokWebSubmitDone(const std::string& id, int attempt) {
    if (grok_web_done_ids_.count(id))
      return;
    if (attempt > 120) {
      LOG(WARNING) << "[grok-web] submit check timed out id=" << id;
      return;
    }
    content::WebContents* contents = web_contents();
    if (!contents)
      return;
    content::RenderFrameHost* frame = contents->GetPrimaryMainFrame();
    if (!frame || !frame->IsRenderFrameLive()) {
      base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
          FROM_HERE,
          base::BindOnce(&GrokFabInjector::CheckGrokWebSubmitDone,
                         weak_factory_.GetWeakPtr(), id, attempt + 1),
          base::Milliseconds(500));
      return;
    }
    const std::string script = base::StringPrintf(
        "(function(){return window.__xplorerGrokWebSubmitDone||'';})()");
    frame->ExecuteJavaScriptInIsolatedWorld(
        base::UTF8ToUTF16(script),
        base::BindOnce(&GrokFabInjector::OnGrokWebSubmitCheckResult,
                       weak_factory_.GetWeakPtr(), id, attempt),
        ISOLATED_WORLD_ID_CHROME_INTERNAL);
  }

  void OnGrokWebSubmitCheckResult(const std::string& id,
                                  int attempt,
                                  base::Value result) {
    if (grok_web_done_ids_.count(id))
      return;
    std::string done;
    if (result.is_string())
      done = result.GetString();
    if (done == id) {
      LOG(INFO) << "[grok-web] submit confirmed id=" << id;
      agent_gateway::ConsumeGrokWebPendingPrompt(id);
      grok_web_done_ids_.insert(id);
      return;
    }
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&GrokFabInjector::CheckGrokWebSubmitDone,
                       weak_factory_.GetWeakPtr(), id, attempt + 1),
        base::Milliseconds(500));
  }

  void RetryGrokWebSubmit() {
    if (++grok_web_submit_attempts_ > kMaxInjectAttempts)
      return;
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&GrokFabInjector::MaybeInjectGrokWebSubmit,
                       weak_factory_.GetWeakPtr()),
        base::Milliseconds(250 * grok_web_submit_attempts_));
  }

  void RetryInject() {
    if (++inject_attempts_ > kMaxInjectAttempts)
      return;
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&GrokFabInjector::MaybeInject,
                       weak_factory_.GetWeakPtr()),
        base::Milliseconds(250 * inject_attempts_));
  }

  int inject_attempts_ = 0;
  int grok_web_submit_attempts_ = 0;
  std::set<std::string> grok_web_done_ids_;
  base::WeakPtrFactory<GrokFabInjector> weak_factory_{this};

  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(GrokFabInjector);

}  // namespace

void AttachGrokFabInjector(content::WebContents* contents) {
  GrokFabInjector::Attach(contents);
  if (auto* injector = GrokFabInjector::FromWebContents(contents))
    injector->RefreshInjection();
}

void RegisterGrokFab(BrowserWindowInterface* browser) {
  if (!browser || !browser->GetProfile() ||
      !browser->GetProfile()->IsRegularProfile()) {
    return;
  }
  TabStripModel* model = browser->GetTabStripModel();
  if (!model)
    return;
  for (int i = 0; i < model->count(); ++i)
    AttachGrokFabInjector(model->GetWebContentsAt(i));
}

}  // namespace grok_companion
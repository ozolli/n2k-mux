// SPDX-License-Identifier: Apache-2.0
// test-web-page.js — logique de src/web_page.html, sans navigateur ni serveur.
//
// Exécute le script de la page dans node avec un DOM factice, lui donne une
// config et un état du réseau, et vérifie ce qu'elle en déduit et ce qu'elle
// écrirait. Lancé par run-tests.sh ; seul : node scripts/test-web-page.js
'use strict';
const fs=require('fs'),path=require('path'),vm=require('vm');
const html=fs.readFileSync(path.join(__dirname,'../src/web_page.html'),'utf8');
const js=html.slice(html.indexOf('<script>')+8,html.lastIndexOf('</script>'));
const el=new Proxy(function(){},{get:(t,k)=>k===Symbol.toPrimitive?()=>'':el,set:()=>true,deleteProperty:()=>true,apply:()=>el});
const RULES={chain:'real',talker:'II',sources:[{name:'SCX',ident:'S1'},{name:'VER',ident:'S2'},{name:'MAD',ident:'S3'},{name:'BB',ident:'S4'},{name:'TB',ident:'S5'}],
 rules:[{pgn:129025,disc:'',mode:'priority',sources:['SCX','VER']},{pgn:130306,disc:'Apparent',mode:'priority',sources:['MAD']},{pgn:130306,disc:'True',mode:'priority',sources:['MAD']},{pgn:130306,disc:'Magnetic',mode:'priority',sources:['MAD']},
  {pgn:128267,disc:'',mode:'min',sources:['BB','TB']},{pgn:129038,disc:'',mode:'fusion',sources:['VER']},{pgn:129039,disc:'',mode:'fusion',sources:['VER']}],
 rates:[{type:'GLL',ms:1000}],ignore:{src:[9],pgn:[262161]},no_n2k:[127233],no_0183:[129291],talkers:[{pgn:129025,tk:'GP'}],sentences:[{pgn:130306,types:['MWV']}]};
const ob=(src,ident,status,v,alive)=>({src,ident,name:'',alive:alive!==false,status,v});
const BM={units:[{pgn:129025,disc:'',sources:[ob(1,'S1','accept',[47.5,-3]),ob(2,'S2','reject_priority',[47.5,-3])]},
 {pgn:130306,disc:'Apparent',sources:[ob(3,'S3','accept',[330,5])]},{pgn:130306,disc:'True (water referenced)',sources:[ob(3,'S3','accept',[300,6])]},{pgn:130306,disc:'True (ground referenced to Nort',sources:[ob(3,'S3','accept',[300,6])]},
 {pgn:128267,disc:'',sources:[ob(4,'S4','accept',[8.2]),ob(5,'S5','accept',[7.9])]}]};
const dev=(src,ident,pg,age)=>({src,ident,mfg:'X',model:'M'+src,age_s:age||0,pgns:pg.map(p=>({pgn:p,count:5}))});
const SRC=[dev(1,'S1',[129025]),dev(2,'S2',[129025]),dev(3,'S3',[130306]),dev(4,'S4',[128267]),dev(5,'S5',[128267])];
const ctx={document:el,window:el,location:{hash:'',hostname:'x'},localStorage:{getItem:()=>null,setItem(){},removeItem(){}},navigator:{language:'fr'},
 matchMedia:()=>({matches:false,addEventListener(){}}),setInterval:()=>0,setTimeout:()=>0,clearTimeout(){},history:{replaceState(){}},TextEncoder,console,
 fetch:async()=>({ok:false,status:404,json:async()=>({})})};
vm.createContext(ctx);
// Les « const » du script ne sont pas des propriétés du contexte : on les expose.
vm.runInContext(js+';globalThis.P={build,attach,arbIni,state,issues,uval,changes,nameErr,rowsOf,uname,val,edit,replaceDev,setName,mergeSrcNames,'
 +'set(a,b,i,l){ARB=a;BASE=b;BASEINI=i;Object.assign(LIVE,l);},get ARB(){return ARB;},rows(){ROWS=rowsOf(ARB);return ROWS;}};',ctx);
const P=ctx.P,copy=x=>JSON.parse(JSON.stringify(x));let bad=0;
function ok(n,c,x){if(!c){bad++;console.log('KO '+n+(x===undefined?'':' : '+(typeof x==='string'?x:JSON.stringify(x))));}}
function start(bm,src,ru){const r=ru||RULES,a=P.build(r),b=P.build(r);P.attach(a,bm);P.attach(b,bm);P.set(a,b,P.arbIni(b),{src:src,bm:bm,stats:{bus_load_pct:3}});}
const unit=(p,d)=>P.ARB.units.find(u=>u.pgn===p&&u.disc===(d||''));
const fake=(r,act,o,t)=>P.edit(null,Object.assign({dataset:Object.assign({act:act,r:r},o)},t));
const row=(p,d)=>P.rows().findIndex(r=>r.some(i=>P.ARB.units[i]===unit(p,d)));

start(BM,SRC);
ok('règle True : préfixe, les deux variantes rattachées',unit(130306,'True').vars.length===2&&!P.ARB.units.some(u=>/water/.test(u.disc)));
ok('tout va bien : aucun point à vérifier',P.issues().length===0,P.issues());
ok('règle prévue mais jamais émise : pas une panne',P.state(P.ARB,unit(130306,'Magnetic'))==='quiet');
ok('min : la valeur montrée est la plus petite',P.uval(P.ARB,unit(128267))==='7,9 m',P.uval(P.ARB,unit(128267)));
ok('angle au vent en 0-180 + bord',P.uval(P.ARB,unit(130306,'Apparent'))==='30° bâbord · 9,7 nds',P.uval(P.ARB,unit(130306,'Apparent')));
ok('position : jamais 60 minutes',P.val(129025,'',[47.9999999,-3])==='48°00,00′N 3°00,00′O',P.val(129025,'',[47.9999999,-3]));
ok('SOG sans COG',P.val(129026,'',[null,0])==='0,0 nds',P.val(129026,'',[null,0]));
ok('AIS réglé à l’identique : une seule ligne',P.rows().filter(r=>r.length>1).length===1);
ok('rien touché : INI inchangé, aucune modification',P.changes().length===0);

// Pannes
let bm=copy(BM),src=copy(SRC);bm.units=bm.units.filter(u=>u.pgn!==130306);bm.units[0].sources=[ob(2,'S2','accept',[47,-3])];bm.units[1].sources.pop();src[0].age_s=src[2].age_s=src[4].age_s=200;start(bm,src);
let is=P.issues();ok('trois appareils éteints : trois points, pas un par donnée',is.length===3,is);
ok('secours signalé et nommé',is.some(i=>/^SCX ne répond pas/.test(i.t)&&/Position \(VER\)/.test(i.x)),is);
ok('perte du vent : un seul nom pour les variantes',is.some(i=>/^MAD/.test(i.t)&&/Plus de : Vent\./.test(i.x)),is);
ok('une seule sonde de profondeur',is.some(i=>/^TB/.test(i.t)&&/Profondeur/.test(i.x)));
bm=copy(BM);bm.units[0].sources=[ob(1,'S1','reject_priority',[]),ob(2,'S2','accept',[47,-3])];start(bm,SRC);
is=P.issues();ok('GPS sans point : « sans mesure »',is.length===1&&/sans mesure/.test(is[0].t),is);
bm=copy(BM);bm.units=bm.units.filter(u=>u.pgn!==130306);start(bm,SRC);
is=P.issues();ok('appareil vivant dont une donnée cesse',is.length===1&&/ne fournit plus/.test(is[0].t),is);

// Modifications
start(BM,SRC);fake(row(129025),'mv',{i:1,d:-1});
ok('priorité inversée',/129025 = VER, SCX\n/.test(P.arbIni()),P.arbIni());ok('annoncée en clair',P.changes().join()==='Position : VER, SCX au lieu de SCX, VER',P.changes());
start(BM,SRC);fake(row(130306,'True'),'n2k',{},{checked:false});
ok('N2K : le PGN entier',P.ARB.units.filter(u=>u.pgn===130306).every(u=>!u.n2k)&&/no_n2k = 127233, 130306\n/.test(P.arbIni())&&P.changes().length===1,P.changes());
start(BM,SRC);fake(row(130306,'True'),'split',{v:'True (water referenced)'});
ok('variante réglée à part, sans perdre [sentence]',/130306\/True \(water referenced\) = MAD\n/.test(P.arbIni())&&/130306 = MWV\n/.test(P.arbIni()),P.arbIni());
start(BM,SRC);fake(row(129038),'add',{},{value:'SCX'});
ok('AIS : tous les types d’un geste',/129038 = fusion: VER, SCX\n129039 = fusion: VER, SCX\n/.test(P.arbIni())&&P.changes().length===1,P.changes());
start(BM,SRC);fake(row(129025),'rate',{ty:'GLL'},{value:'0,5'});ok('rythme en secondes',/GLL = 500\n/.test(P.arbIni()));
ok('réglages sans ligne à l’écran repris',/src = 9\n/.test(P.arbIni())&&/pgn = 262161\n/.test(P.arbIni())&&/no_0183 = 129291\n/.test(P.arbIni())&&/129025 = GP\n/.test(P.arbIni()));

// Noms
src=SRC.concat(dev(6,'S6',[128267]));src[4]=dev(5,'S5',[128267],200);start(BM,src);
ok('appareil neuf signalé',P.issues().some(i=>/^Appareil sans nom/.test(i.t)));
P.replaceDev('S6','TB');ok('remplacement : nom et règles repris, ancienne série oubliée',/TB = S6\n/.test(P.arbIni())&&!/S5/.test(P.arbIni())&&/128267 = min: BB, TB\n/.test(P.arbIni()),P.arbIni());
start(BM,src);P.setName('S6','NEUF');fake(row(128267),'add',{},{value:'\u0001S6'});
ok('appareil neuf utilisable avant d’enregistrer',/NEUF = S6\n/.test(P.arbIni())&&/128267 = min: BB, TB, NEUF\n/.test(P.arbIni()),P.arbIni());
start(BM,src);P.setName('S1','');P.setName('S1','GPS');ok('nom vidé puis retapé : règles gardées',/129025 = GPS, VER\n/.test(P.arbIni()),P.arbIni());
const er=n=>{start(BM,src);P.setName('S6',n);return P.nameErr(P.ARB.sources.find(s=>s.ident==='S6'));};
ok('noms refusés',er('SCX')&&er('A,B')&&er('A=B')&&er('A;B')&&er('min: A')&&er('é'.repeat(12)),1);ok('nom accepté',er('GPS arrière')==='');
console.log(bad?bad+' échec(s)':'page web : tout est bon');process.exit(bad?1:0);

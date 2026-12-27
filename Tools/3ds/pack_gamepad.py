"""Compile a personal US-Spanish permanent_2d pack to the 320 x 240 touch renderer.

Run with Pillow and the local Bluewake format readers. Only layout data for
this screen is compiled. Neither input nor output belongs in a public build.
"""
from pathlib import Path
from functools import lru_cache
import argparse
import re
import struct
import sys
from PIL import Image, ImageDraw, ImageFilter, ImageOps

root = Path(__file__).resolve().parents[2]
sys.path.insert(0,str(root/'Upstream/bluewake/scripts'))
from wwhd.formats import leaves, bflim
from wwhd.font import BitmapFont

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('pack',type=Path)
parser.add_argument('destination',type=Path)
args=parser.parse_args()
files={}
for path,data in leaves(args.pack.read_bytes(),'HD'):
    key=Path(path).name.split('^')[0].split('+')[0]
    files[key]=data
S=3
L=Image.Resampling.LANCZOS
def blank(w,h):
    return Image.new('RGBA',(w,h))
@lru_cache(None)
def tex(name):
    return next(bflim(files[name],name).images())
def scale(im,w,h):
    return im.resize((w,h),L)
def rgba(c):
    return tuple(bytes.fromhex(c))+ (255,)
def tint(im,lo,hi=None,opacity=255):
    m=ImageOps.colorize(im.getchannel(0),'#'+lo,'#'+(hi or lo))
    m.putalpha(im.getchannel(3).point(lambda v:v*opacity//255))
    return m
def mirror(im):
    a=blank(im.width*2,im.height)
    a.paste(im);a.paste(ImageOps.mirror(im),(im.width,0))
    return a
def quad(im):
    a=mirror(im)
    b=blank(a.width,a.height*2)
    b.paste(a);b.paste(ImageOps.flip(a),(0,a.height))
    return b
def gradient(w,h,light,dark):
    return ImageOps.colorize(Image.linear_gradient('L').resize((w,h)),'#'+light,'#'+dark).convert('RGBA')
def light(im,col,alpha):
    return tint(im,col,col,alpha)
def put(target,im,x,y):
    target.alpha_composite(im,(round(x-im.width/2),round(y-im.height/2)))
def shade(im,dist=3,strength=85):
    a=blank(im.width+dist*4,im.height+dist*4)
    put(a,light(im,'271e14',strength).filter(ImageFilter.GaussianBlur(dist)),a.width/2+dist,a.height/2+dist)
    put(a,im,a.width/2,a.height/2)
    return a

# Raw little-endian RGB565 with a separate coverage plane. The 3DS never
# deswizzles Wii U textures or loads a font library at runtime.
tiles={}
def add(key,im,w=None,h=None):
    if w is not None: im=scale(im,w,h or w)
    if key in tiles:raise ValueError(key)
    tiles[key]=im.convert('RGBA')
font=BitmapFont(files['CKingMain.bffnt'])
message_font=BitmapFont(files['CKingMsg.bffnt'])
def lettering(s,fg='ffffff',outline='003a7b'):
    source=font if all(ord(ch) in font.mapping for ch in s) else message_font
    src=source.render(s)
    a=src.getchannel('A')
    # CKingMain encodes its outline as a second coverage level.
    result=Image.new('RGBA',src.size,rgba(outline))
    result.putalpha(a.point(lambda n:min(255,n*2)))
    top=Image.new('RGBA',src.size,rgba(fg))
    top.putalpha(a.point(lambda n:max(0,n*2-255)))
    result.alpha_composite(top)
    return result
def label(s,width,height,fg='ffffff',outline='003a7b'):
    im=lettering(s,fg,outline)
    return scale(im,min(width,round(height*im.width/im.height)),height)

# Nine-slice the same textures as the corresponding window in the layout.
def window(prefix,w,h,edge,low,high):
    dst=blank(w,h)
    for i,hor in enumerate(['L','','R']):
        for j,vert in enumerate(['T','','B']):
            if i==1 and j==1:continue
            name=prefix+hor+vert+'_00'
            x=[0,edge,w-edge][i]; y=[0,edge,h-edge][j]
            width=w-2*edge if i==1 else edge
            height=h-2*edge if j==1 else edge
            dst.paste(scale(tint(tex(name),low,high),width,height),(x,y))
    return dst

def paper(colors,sea):
    bg=scale(tint(tex('ItemBasePattern_00'),*sea),960,720)
    sheet=scale(tint(tex('ItemBasePattern_01'),*colors),912,682)
    mask=Image.new('L',sheet.size,255)
    for key,pos,turn in [('TB',(0,0),0),('TB',(0,666),2),('LR',(0,0),1),('LR',(896,0),3)]:
        edge=tex('RepeatWindow'+key+'_00').getchannel(3)
        strip=Image.new('L',(930,16))
        for x in range(0,930,85):strip.paste(edge.resize((85,16),L),(x,0))
        mask.paste(strip.rotate(turn*90,expand=True),pos)
    sheet.putalpha(mask)
    put(bg,shade(sheet,6,140),480,359)
    return bg

def tabs():
    for j,(name,x,w,deep,mid,bright,ink) in enumerate([
        ('ITEMS',60,92,'005bbe','00abef','00d1ff','004c9a'),
        ('MAP',160,92,'ed8500','ffb309','ffdf35','c46c00'),
        ('OPTIONS',260,92,'4e9200','86cb02','a6e405','386e0a')]):
        for on in (0,1):
            base=tex('MenuBtnBase_00')
            fill=gradient(*base.size,mid,bright)
            dot=tex('MenuBtnDot_00').getchannel(0)
            fill=Image.blend(fill,tint(base,deep,mid),.16)
            fill=Image.composite(fill,tint(base,deep,mid),dot.point(lambda u:190+u//4))
            fill.putalpha(base.getchannel('A'))
            fill=Image.composite(fill,tint(base,deep),base.getchannel(0))
            fill.alpha_composite(light(tex('MenuBtnSpec_00'),'ffffff',68))
            width=w*3+(6 if on else -6)
            height=112 if on else 100
            tab=blank(width+24,126)
            put(tab,scale(tex('MenuBtnShadow_00'),width+12,height+12),tab.width//2,47 if on else 37)
            put(tab,scale(fill,width,height),tab.width//2,46 if on else 35)
            put(tab,label(name,width-58,43 if on else 38,'ffffff',ink),tab.width//2,50 if on else 41)
            add('Tab%d%d'%(j,on),tab,tab.width//3,42)

def button(floor,on):
    kind='BtnFloor' if floor else 'BtnSequence'
    suffix='_00' if floor else '_01'
    mask=tex(kind+'Pattern'+suffix)
    base=gradient(*mask.size,*([('fff8c8','e3c992'),('fff985','ffbc06')][on] if floor else [('85deff','109edc'),('fff992','ffbc04')][on]))
    ink='ad732a' if floor else '047bb3'
    face=Image.composite(base,tint(mask,ink),mask.getchannel(0).point(lambda v:min(255,v*2)))
    face.putalpha(mask.getchannel(3))
    face.alpha_composite(light(tex(kind+'Spec'+suffix),'ffffff',75))
    plate=tex(kind+'Shadow'+suffix)
    dst=blank(*mask.size)
    put(dst,light(plate,'57431e',112).filter(ImageFilter.GaussianBlur(3)),dst.width/2+2,dst.height/2+4)
    dst.alpha_composite(light(plate,'ffffef',255))
    dst.alpha_composite(face)
    return dst

def inventory():
    bg=paper(('7e9387','e9e9d5'),('182f3c','5291a8'))
    # Faint cells keep the order readable while the player still misses items.
    add('Cell',light(tex('MapArea_00'),'8d8a6c',52),39,36)
    # The three buttons stand under the three tabs.
    for x in [60,160,260]:
        cap=tex('DropSlideL_00')
        bar=blank(272,106)
        bar.paste(cap);bar.paste(ImageOps.mirror(cap),(234,0))
        bar.paste(cap.crop((37,0,38,106)).resize((196,106)),(38,0))
        put(bg,scale(tint(bar,'1c191b','f7f7ef',128),264,94),x*3,156)
    for i,(x,k) in enumerate([(42,'Y'),(142,'X'),(241,'Z')]):
        pad=tex('ABXY' if i<2 else 'R')
        put(bg,scale(pad,80 if i<2 else 97,80 if i<2 else 62),x*3,159)
        put(bg,label(k,35,40,'292729','f7f7ef'),x*3-2,155)
    put(bg,scale(tex('Rupy_00'),63,70),87,639)
    add('Inventory',bg,320,240)
def sheet():
    bg=paper(('ad8257','faf0ca'),('362714','ba9354'))
    add('Paper',bg,320,240)
    d=bg.copy()
    w,h=530,564
    main=scale(tint(tex('DMapWindowDust_00'),'8b6025','fff4ce',36),w,h)
    put(d,main,639,396)
    for prefix,lo,hi,op in [('DMapWindowSh','695331','695331',95),('DMapWindow','a9712e','ffe3a6',182),('DMapWindowEm','8c5b21','fff9cb',90)]:
        ring=window(prefix,w,h,76,lo,hi)
        ring.putalpha(ring.getchannel('A').point(lambda x:x*op//255))
        put(d,ring,639,395)
    put(d,scale(tint(tex('DMapFrame_00'),'94662e','956a35',205),505,527),639,395)
    add('Dungeon',d,320,240)
    sea=bg.copy()
    for i in range(7):
        for j in range(7):
            put(sea,scale(light(tex('MapArea_00'),'9e733b',114),70,70),444+i*69,148+j*69)
    put(sea,scale(tint(tex('MapDeco_00'),'94582c','ac6937',120),54,75),92,151)
    put(sea,ImageOps.mirror(scale(tint(tex('MapDeco_00'),'94582c','ac6937',120),54,75)),340,151)
    add('Sea',sea,320,240)
    music=bg.copy()
    put(music,scale(light(tex('BatonSlidInputIcon_00'),'a88c4c',65),472,472),476,373)
    for x in [261,699]:
        for y in [218,373,528]:
            put(music,scale(light(tex('MapArea_00'),'8b6230',62),416,90),x,y)
    add('Music',music,320,240)

def option_menu():
    # The buttons of HD's own save and option screen, in the colours of the tab.
    base=tex('SaveOptionBase_00')
    face=gradient(*base.size,'a6e405','6fb000')
    face=Image.composite(face,tint(base,'4e9200','86cb02'),tex('SaveOptionDot_00').getchannel(0).point(lambda v:215+v//6))
    face.putalpha(base.getchannel('A'))
    face=Image.composite(face,tint(base,'386e0a'),base.getchannel(0))
    face.alpha_composite(light(tex('SaveOptionSpec_00'),'ffffff',60))
    button=blank(600,126)
    put(button,scale(light(tex('SaveOptionSh_00'),'57431e',120).filter(ImageFilter.GaussianBlur(2)),582,118),303,67)
    put(button,scale(face,570,108),300,61)
    for i,name in enumerate(['Display','Sound','Controls']):
        entry=button.copy()
        put(entry,label(name,500,62,'ffffff','386e0a'),300,63)
        add('Menu%d'%i,entry,200,42)
    add('Row',light(tex('MapArea_00'),'b87f2e',46),282,28)
    # The chevrons of HD's small cursor step through the values.
    step=tint(tex('CrsorS_00'),'8a4f10','ffcf2e')
    for i in range(2): add('Step%d'%i,shade(step if i else ImageOps.mirror(step),2,60),24)
    # The ragged bar of the auction is the measure of a volume.
    bar=tex('AuctionMeterBase_00')
    add('MeterOff',tint(bar,'8a5a24','d9bd86'),84,15)
    add('MeterOn',tint(bar,'8a5a24','ffc814'),84,15)

def materials():
    tabs();inventory();sheet();option_menu()
    for i in range(2):
        for name,w in [('Small',80),('Wide',114),('Long',147)]:
            add(name+str(i),button(False,i),w,34)
        add('Floor'+str(i),button(True,i),65,30)
    for name,key,w,h in [('Link','MapLinkFace_00',25,22),('You','MapLinkS_00',21,21),
       ('Key','MapItemIcon_01',31,31),('Chart','MapItemIcon_00',32,32),('Compass','MapItemIcon_02',32,32),
       ('Scroll','MapBtn_00',41,41),('Chest','MapTreasureChest_00',19,19),
       ('Heart','HeartFull_00',21,18),('Coin','Rupy_00',17,19),('Purse','CollectIcon118_08',43,43),
       ('Crest','MapMark_01',31,31),('Flag','MapDirectionArrow_00',16,11)]:
        add(name,tex(key),w,h)
    add('Gold',light(tex('ItemNow_00'),'ffdf13',215).filter(ImageFilter.GaussianBlur(12)),44)
    add('Aqua',light(tex('ItemNow_00'),'00cee9',230).filter(ImageFilter.GaussianBlur(9)),46)
    add('Target',light(tex('MapTreasureMark_00'),'fffb6c',255),13)
    add('Done',light(tex('MapTreasureGet_00'),'fff9cc',255),14)
    add('Ribbon',tint(tex('TitleBase_00'),'ad8147','eed594',208),102,27)
    add('Divider',tint(tex('DecoWind_00'),'b89851','b89851',135),65,20)
    add('Rose',tint(quad(tex('MapWindBase_00')),'8f601f','e4b548'),46)
    arrow=tint(tex('ArrowBase_00'),'ffdf18','ffdf18')
    arrow.alpha_composite(light(tex('ArrowSpec_00'),'ffffff',190))
    for i in range(2):add('Arrow'+str(i),shade(arrow if i else ImageOps.mirror(arrow)),17,28)
    # The sign is a half diamond. Flip the second half to reproduce its UVs.
    base=mirror(tint(tex('BatonSignBase_00'),'edbb17','ffdb31'))
    base.alpha_composite(mirror(tint(tex('BatonSignFrame_00'),'fffadb')))
    for i in range(5):
        icon=base.copy()
        if i:
            sign=mirror(tex('BatonSignArrow_00'))
            icon.alpha_composite(tint(sign,'100a02','ffdc21').rotate(-90*(i-1)))
        else:
            dot=next(v for v in files if v.startswith('BatonSignW') and 'Arrow' not in v)
            icon.alpha_composite(mirror(tint(tex(dot),'181209','f9d62e')))
        add('Note'+str(i),shade(icon,2),23)

def sprites():
    # Preserve the item numbers, including tinted bottles and the upgraded camera.
    for i in range(55):
        add('Item%02d'%i,tex('Icon128_%02d'%i),36)
    for i in range(17):
        if i==10: continue
        # Gear is displayed larger than the inventory. Resample directly
        # from the original asset once instead of upscaling a small icon.
        size = 58 if i in (4,5,11,12,13,14) else 39
        add('Collect%02d'%i,tex('CollectIcon118_%02d'%i),size)
    for i in range(11):
        add('Island%d'%i,tint(tex('MapIsland_%02d'%i),'79572c','b79865'),15)
    for i in range(1,50):
        for j in range(4):
            # Each chart is a separate 100 x 100 detail, not a quarter of a world map.
            add('Detail%d_%d'%(i,j),tex('r%02x_col_%d'%(i,j)),60)

# Native LCD strikes (horizontal and vertical em in pixels). The narrower
# versions keep the baseline and stroke weight of long labels in small boxes.
strikes = [(12,12), (15,16), (13,16), (11,16), (18,18), (22,22)]
glyphs = {}

def typography():
    # Use the in-game text table to keep spelling and regional names consistent.
    raw=files['MenuMiiverseContent_00.msbt'].decode('utf-16-be',errors='ignore')
    places=re.findall('[A-Za-zÁ-ú¡!¿ ?.0-9]{3,}',raw)[1:50]
    if len(places)!=49 or places[43]!='Isla Initia': raise ValueError('Expected US Spanish names')
    # The input pack supplies Spanish names; draw the English names instead.
    places=[
        'Forsaken Fortress','Star Island','Northern Fairy Island','Gale Isle','Crescent Moon Island',
        'Seven-Star Isles','Overlook Island','Four-Eye Reef','Mother and Child Isles','Spectacle Island',
        'Windfall Island','Pawprint Isle','Dragon Roost Island','Flight Control Platform','Western Fairy Island',
        'Rock Spire Isle','Tingle Island','N. Triangle Island','Eastern Fairy Island','Fire Mountain',
        'Star Belt Archipelago','Three-Eye Reef','Greatfish Isle','Cyclops Reef','Six-Eye Reef',
        'Tower of the Gods','E. Triangle Island','Thorned Fairy Island','Needle Rock Isle','Islet of Steel',
        'Stone Watcher Island','S. Triangle Island','Private Oasis','Bomb Island',"Bird's Peak Rock",
        'Diamond Steppe Island','Five-Eye Reef','Shark Island','Southern Fairy Island','Ice Ring Isle',
        'Forest Haven','Cliff Plateau Isles','Horseshoe Island','Outset Island','Headstone Island',
        'Two-Eye Reef','Angular Isles','Boating Course','Five-Star Isles',
    ]
    for i,s in enumerate(places):
        add('Place%d'%i,label(s,94,15,'6e3318','fff0cb'))
    # The font sheet uses half coverage for the outline and full for the face.
    def cell_of(code):
        index=font.mapping[code]
        left,width,adv=font.widths[index]
        cell=Image.new('L',(106,86))
        cell.paste(font.glyph(index).getchannel('A').crop((0,0,width,font.cell_h)),(20+left,6))
        return cell,adv
    # The font has no ú. Its u gets the accent of its é, which is all that é has above e.
    bare,_=cell_of(ord('e'));accented,_=cell_of(ord('é'))
    top=bare.point(lambda v:255*(v>40)).getbbox()[1]
    accent=accented.crop((0,0,106,top));box=accent.getbbox();accent=accent.crop(box)
    def accented_u():
        cell,adv=cell_of(ord('u'))
        l,_,r,_=cell.getbbox()
        cell.paste(accent,((l+r-accent.width)//2,box[1]),accent.point(lambda v:255*(v>0)))
        return cell,adv
    for sx,sy in strikes:
        for code in range(256):
            if not (code in font.mapping and chr(code).isprintable() or chr(code)=='ú'):
                continue
            cell,adv=cell_of(code) if code in font.mapping else accented_u()
            # Split before filtering so a partially covered stroke never turns
            # into outline. Keep the pen origin on a pixel in every strike.
            ox,oy=round(20*sx/64),round(43*sy/64)
            right=(86*sx+63)//64
            bounds=(20-ox*64/sx,43-oy*64/sy,20+right*64/sx,43+(oy+1)*64/sy)
            size=(ox+right,2*oy+1)
            padded=ImageOps.expand(cell,12)
            sample_box=tuple(v+12 for v in bounds)
            edge=padded.point(lambda u:min(255,u*2)).resize(size,L,box=sample_box)
            face=padded.point(lambda u:max(0,u*2-255)).resize(size,L,box=sample_box)
            face=face.point(lambda v:max(0,min(255,round((v-100)*1.12+100))))
            crop=edge.point(lambda v:255*(v>=8)).getbbox() or (ox,oy,ox+1,oy+1)
            name='Glyph%d_%d_%d'%(sx,sy,code)
            glyphs[name]=(adv,crop[0]-ox,crop[1]-oy)
            add(name,Image.merge('RGB',(edge,face,face)).crop(crop))

def floor_tiles():
    # Resolve each picture through its material and texture reference. Floor
    # groups in the six HD layouts include basements and shared rooms.
    floors=[]
    for index in range(6):
        data=files['DungeonMapFloor_%02d.bflyt'%index]
        pos=20
        level=None
        while pos<len(data):
            kind,size=struct.unpack_from('>4sI',data,pos)
            part=data[pos:pos+size];pos+=size
            if kind in (b'txl1',b'mat1'):
                offsets=struct.unpack_from('>'+str(struct.unpack_from('>H',part,8)[0])+'I',part,12)
                if kind==b'txl1':
                    names=[part[12+a:].split(b'\0',1)[0].decode().split('^')[0] for a in offsets]
                else: mats=[struct.unpack_from('>H',part,a+40)[0] for a in offsets]
            if kind not in (b'pan1',b'pic1'):continue
            name=part[12:36].split(b'\0')[0].decode()
            match=re.fullmatch('N_([1-9]F|B[1-9]|Outdoor)_00',name)
            if match:
                group=match[1]
                level=127+int(group[0]) if group.endswith('F') else 128-int(group[1]) if group.startswith('B') else 0
                continue
            if not name.startswith('P_Room_') or not level:continue
            x,y,_,_,_,angle,sx,sy,w,h=struct.unpack_from('>10f',part,44)
            source=names[mats[struct.unpack_from('>H',part,100)[0]]]
            icon=tex(source)
            if sx<0:icon=ImageOps.mirror(icon)
            if sy<0:icon=ImageOps.flip(icon)
            if angle:icon=icon.rotate(angle,expand=True)
            key='Room'+str(len(floors))
            add(key,icon,max(1,round(w*.191)),max(1,round(h*.191)))
            floors.append((index,level,round(77+x*.191),round(77-y*.191),key))
    return floors

def accessories():
    add('ShardBase',tex('TriforceBase_00'),82,66)
    add('Trinity',tex('Triforce_00'),82,66)
    for i in range(8):
        tile=tex('TriforceShards_%02d'%i)
        add('Shard'+str(i),tile,round(tile.width*.55),round(tile.height*.55))
    add('PearlBase',tex('PearlBase_00'),24,24)
    for i in range(3):
        add('Pearl'+str(i),tex('Pearl_%02d'%i),24)
    for i in range(8):
        wind=blank(180,180)
        put(wind,tint(tex('WindArrowNow_01'),'714115','8d5b19'),90,90)
        put(wind,tint(tex('WindArrowNow_00'),'ffc500','ffed25'),90,90)
        add('Wind'+str(i),wind.rotate(180+45*i),55)
    add('Known',light(tex('MapArea_00'),'fff5cd',245),26)
    add('MapWindow',light(tex('MapArea_00'),'a58243',85),99,112)
    add('ChartSea',tint(tex('MapArea_00'),'26558d','4685bf',248),63)
    ribbon=tint(tex('DungeonNameBase_00'),'bb833d','f7dfa0')
    title=blank(322,70)
    title.paste(ribbon);title.paste(ImageOps.mirror(ribbon),(288,0))
    title.paste(ribbon.crop((33,0,34,70)).resize((254,70)),(34,0))
    add('RoomTitle',title,106,26)
    add('Line',mirror(tint(tex('MapFloorLine_00'),'96621c','be884d',120)),95,21)
    add('Side',light(tex('MapArea_00'),'8d6936',60),138,110)
    add('BlueBanner',tint(tex('TitleBase_00'),'1a5e8f','b3e8fd',230),101,21)
    add('Diamond',tex('TriforceMark_00'),27,27)

def pack(dst):
    # Every sprite is 4-byte aligned. Index and dimensions live in the header.
    blob=bytearray()
    enums=[];records=[]
    for name,im in tiles.items():
        enums.append(name)
        w,h=im.size
        records.append('    {%d,%d,%d}, // %s'%(len(blob),w,h,name))
        if name.startswith('Detail'):
            blob.extend(im.getchannel('A').tobytes())
        elif name in glyphs:
            blob.extend(struct.pack('Bbb',*glyphs[name]))
            blob.extend(im.getchannel('R').tobytes())
            blob.extend(im.getchannel('G').tobytes())
        else:
            rgb=bytearray()
            if (w,h)==(320,240):
                # The lower framebuffer stores columns, bottom pixel first.
                im=im.transpose(Image.Transpose.ROTATE_270)
            for r,g,b,a in im.get_flattened_data():
                rgb.extend(struct.pack('<H',((r>>3)<<11)|((g>>2)<<5)|(b>>3)))
            blob.extend(rgb)
            if (w,h)!=(320,240):
                blob.extend(im.getchannel('A').tobytes())
        while len(blob)%4:blob.append(0)
    dst.mkdir(parents=True,exist_ok=True)
    (dst/'gamepad.dat').write_bytes(blob)
    (dst/'gamepad_atlas.hpp').write_text('// Generated by pack_gamepad.py\nnamespace hd {\nconstexpr bool lcdOrder = true;\nenum Id {\n    '+',\n    '.join(enums)+'\n};\nstruct Region {unsigned pos; unsigned short w,h;};\nconstexpr Region regions[]={\n'+'\n'.join(records)+'\n};\n}\n')
    with (dst/'gamepad_atlas.hpp').open('a') as f:
        print('namespace hd { struct Strike {int width, height; unsigned short ids[256];}; constexpr Strike strikes[]={',file=f)
        for sx,sy in strikes:
            ids=['Glyph%d_%d_%d'%(sx,sy,code) for code in range(256)]
            print('    {%d,%d,{'%(sx,sy)+','.join(k if k in glyphs else ids[32] for k in ids)+'}},',file=f)
        print('}; }',file=f)
        print('namespace hd { struct RoomLayer {int map, floor, x, y, id;}; constexpr RoomLayer rooms[]={',file=f)
        for layer in floors: print('    {%d,%d,%d,%d,%s},'%layer,file=f)
        print('}; }',file=f)
    print(f'{len(records)} regions, {len(blob)} bytes')
materials()
accessories()
floors=floor_tiles()
sprites()
typography()
pack(args.destination)

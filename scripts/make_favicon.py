"""Favicon de n2k-mux : carré noir arrondi, « n2k » doré en gras italique, et sous le texte
trois voies qui se rejoignent en une (le multiplexage). Dessiné à 512 px puis réduit ;
en 16 px, le texte seul, plus grand.

N'est relancé que si le dessin change (src/favicon.ico est versionné) :
    python3 -I scripts/make_favicon.py src/favicon.ico
Demande Pillow et la police Liberation Sans (paquet fonts-liberation)."""
import sys
from PIL import Image, ImageDraw, ImageFont, ImageChops

S = 512
FONT = "/usr/share/fonts/truetype/liberation/LiberationSans-BoldItalic.ttf"
OR_HAUT, OR_BAS = (255, 226, 77), (245, 176, 0)

def degrade(w, h):
    g = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / (h - 1)
        g.putpixel((0, y), tuple(round(a + (b - a) * t) for a, b in zip(OR_HAUT, OR_BAS)))
    return g.resize((w, h))

def icone(symbole=True):
    im = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(im).rounded_rectangle((0, 0, S - 1, S - 1), radius=int(S * 0.22), fill=(0, 0, 0, 255))
    masque = Image.new("L", (S, S), 0)
    d = ImageDraw.Draw(masque)
    f = ImageFont.truetype(FONT, int(S * (0.36 if symbole else 0.46)))
    l, t, r, b = d.textbbox((0, 0), "n2k", font=f)
    x, y = (S - (r - l)) // 2 - l, int(S * (0.40 if symbole else 0.50)) - (b - t) // 2 - t
    d.text((x, y), "n2k", font=f, fill=255)
    if not symbole:
        im.paste(degrade(S, S), (0, 0), ImageChops.multiply(masque, im.getchannel("A")))
        return im
    # trois voies → une : de 0,22 S à 0,56 S, puis tout droit jusqu'à 0,78 S
    e = int(S * 0.035)
    ym, xj = int(S * 0.75), int(S * 0.56)
    for dy in (-int(S * 0.085), 0, int(S * 0.085)):
        d.line([(int(S * 0.22), ym + dy), (xj, ym)], fill=255, width=e, joint="curve")
    d.line([(xj, ym), (int(S * 0.78), ym)], fill=255, width=e)
    for (cx, cy) in [(int(S * 0.22), ym - int(S * 0.085)), (int(S * 0.22), ym), (int(S * 0.22), ym + int(S * 0.085))]:
        d.ellipse((cx - e, cy - e, cx + e, cy + e), fill=255)
    d.polygon([(int(S * 0.78), ym - int(e * 1.6)), (int(S * 0.85), ym), (int(S * 0.78), ym + int(e * 1.6))], fill=255)
    im.paste(degrade(S, S), (0, 0), ImageChops.multiply(masque, im.getchannel("A")))
    return im

def ecrire_ico(chemin, imgs):
    """ICO à images PNG (une par taille) : en-tête, répertoire, puis les PNG."""
    import io, struct
    pngs = []
    for i in imgs:
        b = io.BytesIO(); i.save(b, "PNG", optimize=True); pngs.append(b.getvalue())
    off = 6 + 16 * len(imgs)
    out = struct.pack("<HHH", 0, 1, len(imgs))
    for i, p in zip(imgs, pngs):
        out += struct.pack("<BBBBHHII", i.width % 256, i.height % 256, 0, 0, 1, 32, len(p), off)
        off += len(p)
    with open(chemin, "wb") as f:
        f.write(out + b"".join(pngs))

if __name__ == "__main__":
    # 16 px : le texte seul, plus grand (le symbole n'y est qu'une tache)
    im = icone()
    imgs = [icone(symbole=False).resize((16, 16), Image.LANCZOS)] + \
           [im.resize((n, n), Image.LANCZOS) for n in (32, 48)]
    ecrire_ico(sys.argv[1] if len(sys.argv) > 1 else "favicon.ico", imgs)

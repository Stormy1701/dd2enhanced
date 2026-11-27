"""Draw the application icon (runtime/dd2recomp.ico): a dark rounded tile with
a slanted "DD2" over a strip of hazard stripes. Original artwork, no game data.

    py tools/make_icon.py [out.ico]
"""
import sys
from PIL import Image, ImageDraw, ImageFilter, ImageFont

S = 1024  # drawn large, downsampled into every icon size


def font(size):
    for name in ("bahnschrift.ttf", "arialbd.ttf"):
        try:
            f = ImageFont.truetype(f"C:/Windows/Fonts/{name}", size)
            try:
                f.set_variation_by_name("Bold")
            except Exception:
                pass
            return f
        except OSError:
            continue
    return ImageFont.load_default()


def draw():
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    # tile with a vertical gradient
    tile = Image.new("RGBA", (S, S))
    td = ImageDraw.Draw(tile)
    for y in range(S):
        t = y / S
        td.line([(0, y), (S, y)], fill=(int(40 - 18 * t), int(46 - 20 * t), int(60 - 24 * t), 255))
    mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle([24, 24, S - 24, S - 24], radius=200, fill=255)
    img.paste(tile, (0, 0), mask)

    # hazard stripes along the bottom, clipped to the tile
    stripes = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    sd = ImageDraw.Draw(stripes)
    y0, y1 = 700, 840
    sd.rectangle([0, y0, S, y1], fill=(240, 170, 30, 255))
    for x in range(-400, S + 400, 140):
        sd.polygon([(x, y1), (x + 70, y1), (x + 70 + (y1 - y0), y0), (x + (y1 - y0), y0)], fill=(22, 24, 30, 255))
    smask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(smask).rectangle([0, y0, S, y1], fill=255)
    smask = Image.composite(smask, Image.new("L", (S, S), 0), mask)
    img.paste(stripes, (0, 0), smask)

    # slanted lettering: draw upright, shear, then add shadow + outline
    txt = Image.new("RGBA", (S * 2, S), (0, 0, 0, 0))
    f = font(470)
    d = ImageDraw.Draw(txt)
    box = d.textbbox((0, 0), "DD2", font=f)
    tw, th = box[2] - box[0], box[3] - box[1]
    ox, oy = (S * 2 - tw) // 2 - box[0], 330 - th // 2 - box[1]
    d.text((ox, oy), "DD2", font=f, fill=(255, 255, 255, 255), stroke_width=22, stroke_fill=(20, 10, 10, 255))
    d.text((ox, oy), "DD2", font=f, fill=(214, 34, 30, 255))
    # light highlight on the upper half of the letters
    hl = Image.new("RGBA", txt.size, (0, 0, 0, 0))
    ImageDraw.Draw(hl).text((ox, oy), "DD2", font=f, fill=(255, 120, 70, 255))
    hm = Image.new("L", txt.size, 0)
    ImageDraw.Draw(hm).rectangle([0, 0, txt.size[0], oy + box[1] + th * 0.42], fill=255)
    txt = Image.composite(hl, txt, Image.composite(hl.getchannel("A"), Image.new("L", txt.size, 0), hm))
    sh = 0.22
    txt = txt.transform(txt.size, Image.AFFINE, (1, sh, -sh * S * 0.33, 0, 1, 0), Image.BICUBIC)
    txt = txt.crop((S // 2, 0, S // 2 + S, S))
    shadow = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    shadow.paste((0, 0, 0, 170), (18, 22), txt.getchannel("A"))
    shadow = shadow.filter(ImageFilter.GaussianBlur(18))
    img = Image.alpha_composite(img, shadow)
    img = Image.alpha_composite(img, txt)

    # thin rim
    ImageDraw.Draw(img).rounded_rectangle([24, 24, S - 24, S - 24], radius=200, outline=(255, 255, 255, 40), width=10)
    return img


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "runtime/dd2recomp.ico"
    img = draw()
    sizes = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
    img.resize((256, 256), Image.LANCZOS).save(out, sizes=[(s, s) for s in sizes])
    print("wrote", out)


if __name__ == "__main__":
    main()

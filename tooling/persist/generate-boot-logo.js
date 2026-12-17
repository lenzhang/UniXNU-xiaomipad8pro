// Render the installed system's boot glyph with the platform interpreter.
// /usr/bin/osascript -l JavaScript generate-boot-logo.js /path/to/boot-logo.bin
ObjC.import('Foundation')
ObjC.import('CoreText')
ObjC.import('CoreGraphics')

const pointSize = 124
const scale = 2
const alphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'

function bitmapBytes(context, width, height) {
    const image = $.CGBitmapContextCreateImage(context)
    const data = $.CGDataProviderCopyData($.CGImageGetDataProvider(image))
    if (Number($.CFDataGetLength(data)) !== width * height) {
        throw new Error('Unexpected boot logo row stride')
    }
    const encoded = ObjC.unwrap(ObjC.castRefToObject(data).base64EncodedStringWithOptions(0))
    const bytes = new Uint8Array(width * height)
    for (let src = 0, dst = 0; dst < bytes.length; src += 4) {
        const word = (alphabet.indexOf(encoded[src]) << 18) |
                     (alphabet.indexOf(encoded[src + 1]) << 12) |
                     (Math.max(0, alphabet.indexOf(encoded[src + 2])) << 6) |
                      Math.max(0, alphabet.indexOf(encoded[src + 3]))
        bytes[dst++] = word >>> 16
        bytes[dst++] = word >>> 8
        bytes[dst++] = word
    }
    return bytes
}

function crc32(bytes) {
    let crc = 0xffffffff
    for (const byte of bytes) {
        crc ^= byte
        for (let bit = 0; bit < 8; bit++) {
            crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0)
        }
    }
    return (crc ^ 0xffffffff) >>> 0
}

function writeBitmap(path, bytes, width, height) {
    const file = new Uint8Array(32 + bytes.length)
    const header = new DataView(file.buffer)
    // PBLG version 1, packed top-down A8 with a CRC-32 over the payload.
    const fields = [0x474c4250, 1, width, height, 1, width, bytes.length, crc32(bytes)]
    fields.forEach((field, i) => header.setUint32(i * 4, field, true))
    file.set(bytes, 32)
    let encoded = ''
    for (let i = 0; i < file.length; i += 3) {
        const word = (file[i] << 16) | ((file[i + 1] || 0) << 8) | (file[i + 2] || 0)
        encoded += alphabet[word >>> 18] + alphabet[(word >>> 12) & 63] +
                   (i + 1 < file.length ? alphabet[(word >>> 6) & 63] : '=') +
                   (i + 2 < file.length ? alphabet[word & 63] : '=')
    }
    const data = $.NSData.alloc.initWithBase64EncodedStringOptions($(encoded), 0)
    if (!data.writeToFileAtomically(path, true)) {
        throw new Error('Cannot write boot logo')
    }
}

function run(args) {
    if (args.length !== 1) {
        throw new Error('Expected a boot-logo.bin output path')
    }

    const font = $.CTFontCreateUIFontForLanguage(2, pointSize * scale, null) // kCTFontUIFontSystem
    if (!$.CFCharacterSetIsCharacterMember($.CTFontCopyCharacterSet(font), 0xf8ff)) {
        throw new Error('The system UI font did not supply the boot glyph')
    }
    const attributes = $.CFDictionaryCreateMutable(null, 0, null, null)
    $.CFDictionarySetValue(attributes, $.kCTFontAttributeName, font)
    $.CFDictionarySetValue(attributes, $.kCTForegroundColorFromContextAttributeName, $.kCFBooleanTrue)
    const text = $.CFAttributedStringCreate(null, $('\uf8ff'), attributes)
    const line = $.CTLineCreateWithAttributedString(text)

    const bounds = $.CTLineGetBoundsWithOptions(line, 8) // kCTLineBoundsUseGlyphPathBounds
    const {x, y} = bounds.origin
    const {width, height} = bounds.size
    const w = Math.ceil(width)
    const h = Math.ceil(height)
    if (!(w > 0 && w <= 1024 && h > 0 && h <= 1024)) {
        throw new Error('Invalid boot glyph bounds')
    }

    const context = $.CGBitmapContextCreate(null, w, h, 8, w, $.CGColorSpaceCreateDeviceGray(), 0)
    if (!context) {
        throw new Error('Cannot create the offscreen boot logo canvas')
    }
    $.CGContextSetGrayFillColor(context, 0, 1)
    $.CGContextFillRect(context, $.CGRectMake(0, 0, w, h))
    $.CGContextSetShouldSmoothFonts(context, false)
    $.CGContextSetShouldSubpixelQuantizeFonts(context, false)
    $.CGContextSetGrayFillColor(context, 1, 1)
    $.CGContextSetTextPosition(context, (w - width) / 2 - x, (h - height) / 2 - y)
    $.CTLineDraw(line, context)

    const pixels = bitmapBytes(context, w, h)
    if (!pixels.some(pixel => pixel === 255)) {
        throw new Error('The boot glyph has no opaque white pixels')
    }
    writeBitmap(args[0], pixels, w, h)
    return w + 'x' + h + ' at ' + pointSize + ' pt, ' + scale + 'x'
}

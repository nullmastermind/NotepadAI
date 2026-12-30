local L = {}

L.lexer = "zig"

L.singleLineComment = "// "

L.tabSettings = "spaces"
L.tabSize = 4

L.extensions = {
    "zig",
    "zon",
}

L.keywords = {
    [0] = "addrspace align allowzero and anyframe anytype asm async await break callconv catch comptime const continue defer else enum errdefer error export extern fn for if inline linksection noalias noinline nosuspend opaque or orelse packed pub resume return struct suspend switch test threadlocal try union unreachable usingnamespace var volatile while",
    [1] = "anyerror anyopaque bool c_char c_int c_long c_longdouble c_longlong c_short c_uchar c_uint c_ulong c_ulonglong c_ushort comptime_float comptime_int f128 f16 f32 f64 f80 i1 i128 i16 i2 i24 i3 i32 i4 i64 i8 isize noreturn type u1 u128 u16 u2 u21 u24 u29 u3 u32 u4 u5 u6 u64 u7 u8 usize void",
    [2] = "false null true undefined",
}

L.styles = {
    ["DEFAULT"] = {
        id = 0,
        fgColor = rgb(0x000000),
        bgColor = rgb(0xFFFFFF),
    },
    ["COMMENT LINE"] = {
        id = 1,
        fgColor = rgb(0x008000),
        bgColor = rgb(0xFFFFFF),
    },
    ["COMMENT LINE DOC"] = {
        id = 2,
        fgColor = rgb(0x008080),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 2,
    },
    ["COMMENT LINE TOP"] = {
        id = 3,
        fgColor = rgb(0x008080),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 2,
    },
    ["NUMBER"] = {
        id = 4,
        fgColor = rgb(0xFF8000),
        bgColor = rgb(0xFFFFFF),
    },
    ["OPERATOR"] = {
        id = 5,
        fgColor = rgb(0x000080),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 1,
    },
    ["CHARACTER"] = {
        id = 6,
        fgColor = rgb(0x808080),
        bgColor = rgb(0xFFFFFF),
    },
    ["STRING"] = {
        id = 7,
        fgColor = rgb(0x808080),
        bgColor = rgb(0xFFFFFF),
    },
    ["MULTILINE STRING"] = {
        id = 8,
        fgColor = rgb(0x808080),
        bgColor = rgb(0xFFFFFF),
    },
    ["ESCAPECHAR"] = {
        id = 9,
        fgColor = rgb(0x808080),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 1,
    },
    ["IDENTIFIER"] = {
        id = 10,
        fgColor = rgb(0x000000),
        bgColor = rgb(0xFFFFFF),
    },
    ["FUNCTION"] = {
        id = 11,
        fgColor = rgb(0x8000FF),
        bgColor = rgb(0xFFFFFF),
    },
    ["BUILTIN FUNCTION"] = {
        id = 12,
        fgColor = rgb(0x880088),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 1,
    },
    ["KEYWORDS PRIMARY"] = {
        id = 13,
        fgColor = rgb(0x0000FF),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 1,
    },
    ["KEYWORDS SECONDARY"] = {
        id = 14,
        fgColor = rgb(0x8000FF),
        bgColor = rgb(0xFFFFFF),
    },
    ["KEYWORDS TERTIARY"] = {
        id = 15,
        fgColor = rgb(0x0000FF),
        bgColor = rgb(0xFFFFFF),
        fontStyle = 1,
    },
    ["KEYWORDS TYPE"] = {
        id = 16,
        fgColor = rgb(0x8000FF),
        bgColor = rgb(0xFFFFFF),
    },
    ["IDENTIFIER STRING"] = {
        id = 17,
        fgColor = rgb(0x000000),
        bgColor = rgb(0xFFFFFF),
    },
    ["STRING EOL"] = {
        id = 18,
        fgColor = rgb(0xFF0000),
        bgColor = rgb(0xE0C0E0),
    },
}

return L

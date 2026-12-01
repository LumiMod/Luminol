param(
    [ValidateSet('scan', 'convert', 'doc')][string]$Stage = 'scan',
    [Parameter(Mandatory = $true)][string]$Folder,
    [Parameter(Mandatory = $true)][string]$OutDir
)
# Luminol LUT 转换登记（Windows PowerShell 5.1 备用版，无 Python 依赖）
# 与 bake_s5l.py 使用同一套数学：BT.601 Full-Range Direct-YCbCr 33^3 + 0xBEEF 9^3。
$ErrorActionPreference = 'Stop'
$S5L_MAGIC = 0x314C3553
$S5L_VERSION = 1
$S5L_FLAG_BEEF9 = 0x01
$S5L_FLAG_YCBCR33 = 0x04
$REG_DOC = 's5L名称对照.TXT'
$BASE_TXT = 'BASE.TXT'
$MANIFEST = 'S5L.TXT'
$STYLE_NAMES = @{ 1 = '标准'; 2 = 'VLOG'; 3 = '新经典' }
# 0x06E39EB4 9^3 octant slot map（与 bake_s5l.py 完全一致）
$BEEF9 = @(
    0,125,1,126,2,127,3,128,96,405,505,406,506,407,507,408,508,485,16,141,17,142,18,143,19,144,100,421,521,422,522,423,523,424,524,489,32,157,33,158,34,159,35,160,104,437,537,438,538,439,539,440,540,493,48,173,49,174,50,175,51,176,108,453,553,454,554,455,555,456,556,497,64,189,65,190,66,191,67,192,116,225,325,226,326,227,327,228,328,305,585,665,586,666,587,667,588,668,649,241,341,242,342,243,343,244,344,309,601,681,602,682,603,683,604,684,653,257,357,258,358,259,359,260,360,313,617,697,618,698,619,699,620,700,657,273,373,274,374,275,375,276,376,317,633,713,634,714,635,715,636,716,661,289,389,290,390,291,391,292,392,321,4,129,5,130,6,131,7,132,97,409,509,410,510,411,511,412,512,486,20,145,21,146,22,147,23,148,101,425,525,426,526,427,527,428,528,490,36,161,37,162,38,163,39,164,105,441,541,442,542,443,543,444,544,494,52,177,53,178,54,179,55,180,109,457,557,458,558,459,559,460,560,498,68,193,69,194,70,195,71,196,117,229,329,230,330,231,331,232,332,306,589,669,590,670,591,671,592,672,650,245,345,246,346,247,347,248,348,310,605,685,606,686,607,687,608,688,654,261,361,262,362,263,363,264,364,314,621,701,622,702,623,703,624,704,658,277,377,278,378,279,379,280,380,318,637,717,638,718,639,719,640,720,662,293,393,294,394,295,395,296,396,322,8,133,9,134,10,135,11,136,98,413,513,414,514,415,515,416,516,487,24,149,25,150,26,151,27,152,102,429,529,430,530,431,531,432,532,491,40,165,41,166,42,167,43,168,106,445,545,446,546,447,547,448,548,495,56,181,57,182,58,183,59,184,110,461,561,462,562,463,563,464,564,499,72,197,73,198,74,199,75,200,118,233,333,234,334,235,335,236,336,307,593,673,594,674,595,675,596,676,651,249,349,250,350,251,351,252,352,311,609,689,610,690,611,691,612,692,655,265,365,266,366,267,367,268,368,315,625,705,626,706,627,707,628,708,659,281,381,282,382,283,383,284,384,319,641,721,642,722,643,723,644,724,663,297,397,298,398,299,399,300,400,323,12,137,13,138,14,139,15,140,99,417,517,418,518,419,519,420,520,488,28,153,29,154,30,155,31,156,103,433,533,434,534,435,535,436,536,492,44,169,45,170,46,171,47,172,107,449,549,450,550,451,551,452,552,496,60,185,61,186,62,187,63,188,111,465,565,466,566,467,567,468,568,500,76,201,77,202,78,203,79,204,119,237,337,238,338,239,339,240,340,308,597,677,598,678,599,679,600,680,652,253,353,254,354,255,355,256,356,312,613,693,614,694,615,695,616,696,656,269,369,270,370,271,371,272,372,316,629,709,630,710,631,711,632,712,660,285,385,286,386,287,387,288,388,320,645,725,646,726,647,727,648,728,664,301,401,302,402,303,403,304,404,324,80,205,81,206,82,207,83,208,120,469,569,470,570,471,571,472,572,501,84,209,85,210,86,211,87,212,121,473,573,474,574,475,575,476,576,502,88,213,89,214,90,215,91,216,122,477,577,478,578,479,579,480,580,503,92,217,93,218,94,219,95,220,123,481,581,482,582,483,583,484,584,504,112,221,113,222,114,223,115,224,124
)

function Clamp01([double]$v) { if ($v -lt 0.0) { 0.0 } elseif ($v -gt 1.0) { 1.0 } else { $v } }

function Get-Sources([string]$dir) {
    if (-not (Test-Path -LiteralPath $dir)) { return @() }
    return @(Get-ChildItem -LiteralPath $dir -File | Where-Object { $_.Extension.ToLowerInvariant() -in @('.cube', '.vlt') } | Sort-Object Name)
}

function Get-S5LTitle([string]$path) {
    try {
        $fs = [IO.File]::OpenRead($path)
        try {
            $hdr = New-Object byte[] 40
            $read = $fs.Read($hdr, 0, 40)
        } finally { $fs.Dispose() }
    } catch { return $null }
    if ($read -lt 40) { return $null }
    if ([BitConverter]::ToUInt32($hdr, 0) -ne $S5L_MAGIC) { return $null }
    $t = [Text.Encoding]::UTF8.GetString($hdr, 16, 24)
    $z = $t.IndexOf([char]0)
    if ($z -ge 0) { $t = $t.Substring(0, $z) }
    return $t
}

function Load-Lut([string]$path) {
    $title = [IO.Path]::GetFileNameWithoutExtension($path)
    if ($title.Length -gt 20) { $title = $title.Substring(0, 20) }
    $lines = [IO.File]::ReadAllLines($path, [Text.Encoding]::UTF8)
    $n = 17
    $skip1d = 0
    $isVlt = $path.ToLowerInvariant().EndsWith('.vlt')
    $vals = New-Object 'System.Collections.Generic.List[double]'
    foreach ($raw in $lines) {
        $line = $raw.Trim([char]0xFEFF).Trim()
        if ($line.Length -eq 0 -or $line.StartsWith('#')) { continue }
        $upper = $line.ToUpperInvariant()
        if ($upper.StartsWith('TITLE')) {
            $m = [regex]::Match($line, '"([^"]+)"')
            if ($m.Success) {
                $title = $m.Groups[1].Value.Trim()
                if ($title.Length -gt 20) { $title = $title.Substring(0, 20) }
            }
            continue
        }
        if ($upper.StartsWith('VLT_')) { $isVlt = $true; $n = 17; continue }
        if ($upper.StartsWith('LUT_1D_SIZE')) {
            $p = $line.Split(' ', [StringSplitOptions]::RemoveEmptyEntries)
            if ($p.Count -ge 2) { $skip1d = [int]$p[1] }
            continue
        }
        if ($upper.StartsWith('LUT_3D_SIZE') -or $upper.StartsWith('LUT_3D')) {
            $p = $line.Split(' ', [StringSplitOptions]::RemoveEmptyEntries)
            if ($p.Count -ge 2) { $n = [int]$p[$p.Count - 1] }
            continue
        }
        if ($upper.StartsWith('DOMAIN_MIN') -or $upper.StartsWith('DOMAIN_MAX')) { continue }
        if ('0123456789.-+'.IndexOf($line[0]) -lt 0) { continue }
        if ($skip1d -gt 0) { $skip1d--; continue }
        $p = $line.Split(' ', [StringSplitOptions]::RemoveEmptyEntries)
        if ($p.Count -ge 3) {
            $r = [double]::Parse($p[0], [Globalization.CultureInfo]::InvariantCulture)
            $g = [double]::Parse($p[1], [Globalization.CultureInfo]::InvariantCulture)
            $b = [double]::Parse($p[2], [Globalization.CultureInfo]::InvariantCulture)
            if ($isVlt -or $r -gt 2.0 -or $g -gt 2.0 -or $b -gt 2.0) {
                $isVlt = $true
                $vals.Add((Clamp01($r / 4095.0)))
                $vals.Add((Clamp01($g / 4095.0)))
                $vals.Add((Clamp01($b / 4095.0)))
            } else {
                $vals.Add((Clamp01($r)))
                $vals.Add((Clamp01($g)))
                $vals.Add((Clamp01($b)))
            }
        }
    }
    $expected = $n * $n * $n
    if ($vals.Count -lt $expected * 3) {
        throw ("{0}: expected {1} RGB triplets for {2}^3, got {3}" -f $path, $expected, $n, [int]($vals.Count / 3))
    }
    return @{ N = $n; Data = $vals.ToArray(); Title = $title }
}

$MASK32 = [int64]4294967295
$CRC_POLY = [int64]3988292384

function Build-CrcTable() {
    $tbl = New-Object 'int64[]' 256
    for ($i = 0; $i -lt 256; $i++) {
        $c = [int64]$i
        for ($k = 0; $k -lt 8; $k++) {
            if ($c -band 1) { $c = $CRC_POLY -bxor ($c -shr 1) } else { $c = $c -shr 1 }
        }
        $tbl[$i] = $c -band $MASK32
    }
    return $tbl
}

function Get-Crc32([byte[]]$data, [int]$start, [int]$len, [int64[]]$tbl) {
    $c = $MASK32
    $end = $start + $len
    for ($i = $start; $i -lt $end; $i++) {
        $c = $tbl[(($c -bxor $data[$i]) -band 0xFF)] -bxor ($c -shr 8)
    }
    return ($c -bxor $MASK32) -band $MASK32
}

function Bake-S5L([hashtable]$lut, [string]$title, [int]$grid) {
    $n = [int]$lut.N
    $data = $lut.Data
    $n2 = $n * $n
    $scale = [double]($n - 1)
    $grid2 = $grid * $grid
    $nodes = $grid * $grid * $grid
    $total = 64 + 2944 + $nodes * 4
    $buf = New-Object byte[] $total

    # --- 0xBEEF 9^3 ISP 取景表 ---
    $bs = 64
    $buf[$bs] = 0xEF; $buf[$bs + 1] = 0xBE
    $buf[$bs + 2] = 1; $buf[$bs + 3] = 0
    for ($b6i = 0; $b6i -lt 9; $b6i++) {
        $bf = $b6i / 8.0
        for ($g6i = 0; $g6i -lt 9; $g6i++) {
            $gf = $g6i / 8.0
            for ($r6i = 0; $r6i -lt 9; $r6i++) {
                $rf = $r6i / 8.0
                # 采样（四面体插值，边界收敛到 n-2）
                $xr = (Clamp01($rf)) * $scale; $xg = (Clamp01($gf)) * $scale; $xb = (Clamp01($bf)) * $scale
                $ir = [int][Math]::Floor($xr); if ($ir -gt $n - 2) { $ir = $n - 2 }
                $ig = [int][Math]::Floor($xg); if ($ig -gt $n - 2) { $ig = $n - 2 }
                $ib = [int][Math]::Floor($xb); if ($ib -gt $n - 2) { $ib = $n - 2 }
                $dr = $xr - $ir; $dg = $xg - $ig; $db = $xb - $ib
                $base = ($ib * $n2 + $ig * $n + $ir) * 3
                $c0r = $data[$base]; $c0g = $data[$base + 1]; $c0b = $data[$base + 2]
                $c7i = $base + ($n2 + $n + 1) * 3
                $c7r = $data[$c7i]; $c7g = $data[$c7i + 1]; $c7b = $data[$c7i + 2]
                if ($dr -ge $dg) {
                    if ($dg -ge $db) { $c1i = $base + 3; $c2i = $base + ($n + 1) * 3; $w1 = $dr; $w2 = $dg; $w3 = $db }
                    elseif ($dr -ge $db) { $c1i = $base + 3; $c2i = $base + ($n2 + 1) * 3; $w1 = $dr; $w2 = $db; $w3 = $dg }
                    else { $c1i = $base + $n2 * 3; $c2i = $base + ($n2 + 1) * 3; $w1 = $db; $w2 = $dr; $w3 = $dg }
                } else {
                    if ($db -gt $dg) { $c1i = $base + $n2 * 3; $c2i = $base + ($n2 + $n) * 3; $w1 = $db; $w2 = $dg; $w3 = $dr }
                    elseif ($db -gt $dr) { $c1i = $base + $n * 3; $c2i = $base + ($n2 + $n) * 3; $w1 = $dg; $w2 = $db; $w3 = $dr }
                    else { $c1i = $base + $n * 3; $c2i = $base + ($n + 1) * 3; $w1 = $dg; $w2 = $dr; $w3 = $db }
                }
                $ro = $c0r + ($data[$c1i] - $c0r) * $w1 + ($data[$c2i] - $data[$c1i]) * $w2 + ($c7r - $data[$c2i]) * $w3
                $go = $c0g + ($data[$c1i + 1] - $c0g) * $w1 + ($data[$c2i + 1] - $data[$c1i + 1]) * $w2 + ($c7g - $data[$c2i + 1]) * $w3
                $bo = $c0b + ($data[$c1i + 2] - $c0b) * $w1 + ($data[$c2i + 2] - $data[$c1i + 2]) * $w2 + ($c7b - $data[$c2i + 2]) * $w3
                $r6 = [int][Math]::Round((Clamp01($ro)) * 63.0)
                $g6 = [int][Math]::Round((Clamp01($go)) * 63.0)
                $b6 = [int][Math]::Round((Clamp01($bo)) * 63.0)
                if ($r6 -lt 0) { $r6 = 0 } elseif ($r6 -gt 63) { $r6 = 63 }
                if ($g6 -lt 0) { $g6 = 0 } elseif ($g6 -gt 63) { $g6 = 63 }
                if ($b6 -lt 0) { $b6 = 0 } elseif ($b6 -gt 63) { $b6 = 63 }
                $slot = [int]$BEEF9[$b6i * 81 + $g6i * 9 + $r6i]
                $w0 = ($r6 -band 0x3F) -bor (($b6 -band 0x3F) -shl 6) -bor (($g6 -band 0x0F) -shl 12)
                $w1v = ($g6 -shr 4) -band 0x03
                $off = $bs + 4 + $slot * 4
                $buf[$off] = [byte]($w0 -band 0xFF)
                $buf[$off + 1] = [byte](($w0 -shr 8) -band 0xFF)
                $buf[$off + 2] = [byte]$w1v
                $buf[$off + 3] = 0
            }
        }
    }

    # --- Direct-YCbCr 33^3 照片表 ---
    $step = 8
    $ys = 64 + 2944
    $idx = 0
    for ($crI = 0; $crI -lt $grid; $crI++) {
        $cr = [double]([Math]::Min($crI * $step, 255) - 128)
        for ($cbI = 0; $cbI -lt $grid; $cbI++) {
            $cb = [double]([Math]::Min($cbI * $step, 255) - 128)
            for ($yI = 0; $yI -lt $grid; $yI++) {
                $y = [double][Math]::Min($yI * $step, 255)
                $r = (Clamp01(($y + 1.402 * $cr) / 255.0))
                $g = (Clamp01(($y - 0.344136 * $cb - 0.714136 * $cr) / 255.0))
                $b = (Clamp01(($y + 1.772 * $cb) / 255.0))
                $xr = $r * $scale; $xg = $g * $scale; $xb = $b * $scale
                $ir = [int][Math]::Floor($xr); if ($ir -gt $n - 2) { $ir = $n - 2 }
                $ig = [int][Math]::Floor($xg); if ($ig -gt $n - 2) { $ig = $n - 2 }
                $ib = [int][Math]::Floor($xb); if ($ib -gt $n - 2) { $ib = $n - 2 }
                $dr = $xr - $ir; $dg = $xg - $ig; $db = $xb - $ib
                $base = ($ib * $n2 + $ig * $n + $ir) * 3
                $c0r = $data[$base]; $c0g = $data[$base + 1]; $c0b = $data[$base + 2]
                $c7i = $base + ($n2 + $n + 1) * 3
                $c7r = $data[$c7i]; $c7g = $data[$c7i + 1]; $c7b = $data[$c7i + 2]
                if ($dr -ge $dg) {
                    if ($dg -ge $db) { $c1i = $base + 3; $c2i = $base + ($n + 1) * 3; $w1 = $dr; $w2 = $dg; $w3 = $db }
                    elseif ($dr -ge $db) { $c1i = $base + 3; $c2i = $base + ($n2 + 1) * 3; $w1 = $dr; $w2 = $db; $w3 = $dg }
                    else { $c1i = $base + $n2 * 3; $c2i = $base + ($n2 + 1) * 3; $w1 = $db; $w2 = $dr; $w3 = $dg }
                } else {
                    if ($db -gt $dg) { $c1i = $base + $n2 * 3; $c2i = $base + ($n2 + $n) * 3; $w1 = $db; $w2 = $dg; $w3 = $dr }
                    elseif ($db -gt $dr) { $c1i = $base + $n * 3; $c2i = $base + ($n2 + $n) * 3; $w1 = $dg; $w2 = $db; $w3 = $dr }
                    else { $c1i = $base + $n * 3; $c2i = $base + ($n + 1) * 3; $w1 = $dg; $w2 = $dr; $w3 = $db }
                }
                $ro = $c0r + ($data[$c1i] - $c0r) * $w1 + ($data[$c2i] - $data[$c1i]) * $w2 + ($c7r - $data[$c2i]) * $w3
                $go = $c0g + ($data[$c1i + 1] - $c0g) * $w1 + ($data[$c2i + 1] - $data[$c1i + 1]) * $w2 + ($c7g - $data[$c2i + 1]) * $w3
                $bo = $c0b + ($data[$c1i + 2] - $c0b) * $w1 + ($data[$c2i + 2] - $data[$c1i + 2]) * $w2 + ($c7b - $data[$c2i + 2]) * $w3
                $r255 = (Clamp01($ro)) * 255.0; $g255 = (Clamp01($go)) * 255.0; $b255 = (Clamp01($bo)) * 255.0
                $yo = [int][Math]::Round(0.299 * $r255 + 0.587 * $g255 + 0.114 * $b255)
                if ($yo -lt 0) { $yo = 0 } elseif ($yo -gt 255) { $yo = 255 }
                $cbo = [int][Math]::Round(-0.168736 * $r255 - 0.331264 * $g255 + 0.5 * $b255)
                if ($cbo -lt -128) { $cbo = -128 } elseif ($cbo -gt 127) { $cbo = 127 }
                $cro = [int][Math]::Round(0.5 * $r255 - 0.418688 * $g255 - 0.081312 * $b255)
                if ($cro -lt -128) { $cro = -128 } elseif ($cro -gt 127) { $cro = 127 }
                $cbo += 128; $cro += 128
                $o = $ys + $idx * 4
                $buf[$o] = [byte]$yo
                $buf[$o + 1] = [byte]$cbo
                $buf[$o + 2] = [byte]$cro
                $buf[$o + 3] = 0
                $idx++
            }
        }
    }

    # --- 头部 + CRC32 ---
    $tbl = Build-CrcTable
    $crc = Get-Crc32 $buf 64 ($total - 64) $tbl
    [BitConverter]::GetBytes([uint32]$S5L_MAGIC).CopyTo($buf, 0)
    [BitConverter]::GetBytes([uint32]$S5L_VERSION).CopyTo($buf, 4)
    [BitConverter]::GetBytes([uint32]($S5L_FLAG_BEEF9 -bor $S5L_FLAG_YCBCR33)).CopyTo($buf, 8)
    [BitConverter]::GetBytes([uint32]$crc).CopyTo($buf, 12)
    $tb = [Text.Encoding]::UTF8.GetBytes($title)
    if ($tb.Length -gt 23) {
        $cut = 23
        while ($cut -gt 0 -and ($tb[$cut] -band 0xC0) -eq 0x80) { $cut-- }
        $tb = $tb[0..($cut - 1)]
    }
    [Array]::Copy($tb, 0, $buf, 16, $tb.Length)
    return $buf
}

function Read-Registry([string]$doc) {
    $reg = @{}
    if (Test-Path -LiteralPath $doc) {
        foreach ($line in [IO.File]::ReadAllLines($doc, [Text.Encoding]::UTF8)) {
            $t = $line.Trim()
            if ($t.Length -eq 0 -or $t.StartsWith('#')) { continue }
            $p = $line.Split("`t")
            if ($p.Count -lt 2) { continue }
            $key = [IO.Path]::GetFileNameWithoutExtension($p[1].Trim()).ToLowerInvariant()
            if ($key.Length -gt 0 -and $p[0].Trim().Length -gt 0) { $reg[$key] = $p[0].Trim() }
        }
    }
    return $reg
}

function Read-BaseStyles([string]$path) {
    $m = @{}
    if (Test-Path -LiteralPath $path) {
        foreach ($line in [IO.File]::ReadAllLines($path, [Text.Encoding]::UTF8)) {
            if ($line.IndexOf('=') -lt 0) { continue }
            $kv = $line.Split('=', 2)
            $name = $kv[0].Substring($kv[0].LastIndexOf(':') + 1).Trim().ToUpperInvariant()
            $v = 0
            if ([int]::TryParse($kv[1].Trim(), [ref]$v)) { $m[$name] = $v }
        }
    }
    return $m
}

function Write-RegistryDoc([string]$doc, $sources, [string]$outDir, [hashtable]$reg) {
    $styles = Read-BaseStyles (Join-Path $outDir $BASE_TXT)
    $lines = New-Object 'System.Collections.Generic.List[string]'
    $lines.Add('# Luminol LUT 对照表（S5L <-> Folder 源文件），由一键转换脚本自动维护')
    $lines.Add('# 请勿手工删改；新增 LUT 请放进 Folder 后重新运行脚本')
    $lines.Add("# S5L编号`t源文件`t基准格调")
    foreach ($kv in ($reg.GetEnumerator() | Sort-Object Value)) {
        $cands = @($sources | Where-Object { $_.BaseName.Trim().ToLowerInvariant() -eq $kv.Key })
        $real = if ($cands.Count -gt 0) { $cands[0].Name } else { $kv.Key }
        $st = 0
        if ($styles.ContainsKey($kv.Value.ToUpperInvariant())) { $st = $styles[$kv.Value.ToUpperInvariant()] }
        $stName = if ($STYLE_NAMES.ContainsKey($st)) { $STYLE_NAMES[$st] } else { '未设置' }
        $lines.Add(("{0}`t{1}`t{2}" -f $kv.Value, $real, $stName))
    }
    [IO.File]::WriteAllText($doc, (($lines -join "`n") + "`n"), (New-Object Text.UTF8Encoding($false)))
}

function Test-S5LExists([string]$outDir, [string]$name) {
    return (Test-Path -LiteralPath (Join-Path $outDir $name)) -or (Test-Path -LiteralPath (Join-Path $outDir $name.ToUpperInvariant()))
}

function Prune-Base([string]$path, [string]$outDir) {
    if (-not (Test-Path -LiteralPath $path)) { return 0 }
    $kept = New-Object 'System.Collections.Generic.List[string]'
    $removed = 0
    foreach ($line in [IO.File]::ReadAllLines($path, [Text.Encoding]::UTF8)) {
        $s = $line.Trim()
        if ($s.ToUpperInvariant().StartsWith('A:') -and $s.Contains('=')) {
            $name = $s.Substring(2).Split('=')[0].Trim()
            if ($name.Length -gt 0 -and -not (Test-S5LExists $outDir $name)) { $removed++; continue }
        }
        $kept.Add($line)
    }
    if ($removed -gt 0) {
        $txt = if ($kept.Count -gt 0) { ($kept -join "`n") + "`n" } else { "" }; [IO.File]::WriteAllText($path, $txt, (New-Object Text.UTF8Encoding($false)))
    }
    return $removed
}

function Write-Manifest([string]$outDir) {
    $names = @(Get-ChildItem -LiteralPath $outDir -Filter '*.S5L' -File | Where-Object { $_.BaseName -match '^\d+$' } | ForEach-Object { $_.Name }) | Sort-Object -Unique
    $body = "# Lumix DC-S5 LUT Manifest (FAT32 8.3)`n" + (($names -join "`n")) + "`n"
    [IO.File]::WriteAllText((Join-Path $outDir $MANIFEST), $body, (New-Object Text.ASCIIEncoding))
}

function Next-S5LIndex([string]$outDir) {
    $mx = 0
    foreach ($p in (Get-ChildItem -LiteralPath $outDir -Filter '*.S5L' -File)) {
        $v = 0
        if ([int]::TryParse($p.BaseName, [ref]$v) -and $v -gt $mx) { $mx = $v }
    }
    return $mx + 1
}

# ---------------- 主流程 ----------------
$doc = Join-Path $OutDir $REG_DOC
$sources = Get-Sources $Folder
$reg = Read-Registry $doc
$boot = $false
if ($reg.Count -eq 0) {
    $boot = $true
    $stems = @{}
    foreach ($p in $sources) { $stems[$p.BaseName.Trim().ToLowerInvariant()] = $true }
    foreach ($p in (Get-ChildItem -LiteralPath $OutDir -Filter '*.S5L' -File | Sort-Object Name -Descending)) {
        $t = Get-S5LTitle $p.FullName
        if ($null -ne $t) {
            $k = $t.Trim().ToLowerInvariant()
            if ($stems.ContainsKey($k)) { $reg[$k] = $p.Name }
        }
    }
}
# 清理已不存在的 S5L 记录
foreach ($k in @($reg.Keys)) {
    if (-not (Test-Path -LiteralPath (Join-Path $OutDir $reg[$k]))) { $reg.Remove($k) }
}
$pending = New-Object 'System.Collections.Generic.List[object]'
$seen = @{}
foreach ($p in $sources) {
    $k = $p.BaseName.Trim().ToLowerInvariant()
    if (-not $reg.ContainsKey($k) -and -not $seen.ContainsKey($k)) { $seen[$k] = $true; $pending.Add($p) }
}

if ($Stage -eq 'scan') {
    Write-Output ("[扫描] Folder 源文件 {0} 个，已登记 {1} 个，待转换 {2} 个" -f $sources.Count, $reg.Count, $pending.Count)
    $groups = @{}
    foreach ($p in $sources) {
        $k = $p.BaseName.Trim().ToLowerInvariant()
        if (-not $groups.ContainsKey($k)) { $groups[$k] = New-Object 'System.Collections.Generic.List[string]' }
        $groups[$k].Add($p.Name)
    }
    $dups = @($groups.Values | Where-Object { $_.Count -gt 1 })
    Write-Output ("[扫描] 同名不同格式文件 {0} 组（每组只转换一次，取列表第一个）" -f $dups.Count)
    foreach ($g in ($dups | Sort-Object { $_[0] })) { Write-Output ('  ' + ($g -join ' / ')) }
    if ($boot) { Write-Output '[扫描] 未找到对照表，已根据现有 S5L 标题自动重建登记表' }
    $i = 0
    foreach ($p in $pending) {
        if ($i -ge 20) { break }
        Write-Output ('  待转换: ' + $p.Name)
        $i++
    }
    if ($pending.Count -gt 20) { Write-Output ("  ... 其余 {0} 个" -f ($pending.Count - 20)) }
    exit 0
}

if ($Stage -eq 'convert') {
    if ($pending.Count -eq 0) { Write-Output '[转换] 没有新增 LUT，无需转换' }
    $idx = Next-S5LIndex $OutDir
    $ok = 0; $fail = 0
    foreach ($src in $pending) {
        try {
            $lut = Load-Lut $src.FullName
            $name = $src.BaseName.Trim()
            if ($name.Length -gt 23) { $name = $name.Substring(0, 23) }
            $blob = Bake-S5L $lut $name 33
            $fname = '{0:D3}.S5L' -f $idx
            [IO.File]::WriteAllBytes((Join-Path $OutDir $fname), $blob)
            $reg[$src.BaseName.Trim().ToLowerInvariant()] = $fname
            Write-Output ("[转换] {0} ({1}^3) -> {2} ({3})" -f $src.Name, $lut.N, $fname, $name)
            $idx++
            $ok++
        } catch {
            Write-Output ("[失败] {0}: {1}" -f $src.Name, $_.Exception.Message)
            $fail++
        }
    }
    Write-RegistryDoc $doc $sources $OutDir $reg
    Write-Manifest $OutDir
    $pruned = Prune-Base (Join-Path $OutDir $BASE_TXT) $OutDir
    Write-Output ("[转换] 成功 {0} 个，失败 {1} 个；共登记 {2} 个；清理失效 BASE 行 {3} 条" -f $ok, $fail, $reg.Count, $pruned)
    if ($fail -gt 0) { exit 1 }
    exit 0
}

if ($Stage -eq 'doc') {
    Write-RegistryDoc $doc $sources $OutDir $reg
    Write-Manifest $OutDir
    $pruned = Prune-Base (Join-Path $OutDir $BASE_TXT) $OutDir
    $bad = 0
    foreach ($s5l in (@($reg.Values) | Sort-Object -Unique)) {
        if ($null -eq (Get-S5LTitle (Join-Path $OutDir $s5l))) {
            Write-Output ("[校验失败] {0} 头部损坏或不是 S5L1 文件" -f $s5l)
            $bad++
        }
    }
    Write-Output ("[文档] 已生成 {0}（{1} 条）；清理失效 BASE 行 {2} 条；校验异常 {3} 个" -f $REG_DOC, $reg.Count, $pruned, $bad)
    if ($bad -gt 0) { exit 1 }
    exit 0
}
exit 2

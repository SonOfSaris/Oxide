# Makes gipui.ico from logo.svg. Run it after changing logo.svg, then build:
#
#   powershell -ExecutionPolicy Bypass -File tools\gipui\make-icon.ps1
#
# Microsoft Edge, run without a window, draws the logo at each icon size, so
# every size comes straight from the vector drawing rather than from a
# shrunken picture. The sizes up to 64 are stored as plain 32-bit bitmaps and
# 256 as a PNG, which is the mix Windows' own icons use.
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$svg = Join-Path $here 'logo.svg'
$ico = Join-Path $here 'gipui.ico'
$sizes = 16, 20, 24, 32, 40, 48, 64, 256

$edge = "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe", "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe" |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $edge) { throw 'Microsoft Edge was not found.' }

# A page that draws the logo on a canvas at each size and leaves, as text, one
# line per size: the size, its pixels (RGBA) and the same picture as a PNG.
$b64 = [Convert]::ToBase64String([IO.File]::ReadAllBytes($svg))
$page = @"
<!DOCTYPE html><meta charset="utf-8"><pre id="out"></pre><script>
const img = new Image();
img.onload = () => {
  const lines = [];
  for (const s of [$($sizes -join ',')]) {
    const c = document.createElement('canvas'); c.width = c.height = s;
    const g = c.getContext('2d'); g.drawImage(img, 0, 0, s, s);
    const d = g.getImageData(0, 0, s, s).data; let bin = '';
    for (let i = 0; i < d.length; i++) bin += String.fromCharCode(d[i]);
    lines.push('ICON ' + s + ' ' + btoa(bin) + ' ' + c.toDataURL('image/png').split(',')[1]);
  }
  document.getElementById('out').textContent = '\n' + lines.join('\n') + '\n';
};
img.src = 'data:image/svg+xml;base64,$b64';
</script>
"@
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("gipui-icon-" + [Guid]::NewGuid().ToString('N') + '.html')
[IO.File]::WriteAllText($tmp, $page)
try {
    $start = New-Object Diagnostics.ProcessStartInfo $edge
    $start.Arguments = '--headless --disable-gpu --virtual-time-budget=10000 --dump-dom "' + ([Uri]$tmp).AbsoluteUri + '"'
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true   # the finished page
    $start.RedirectStandardError = $true    # Edge's own chatter
    # A Windows compatibility setting handed down by whatever started this
    # script makes Edge print nothing at all (seen with
    # __COMPAT_LAYER=DetectorsAppHealth, which a shell started from a packaged
    # app carries). Edge is started without it.
    $start.EnvironmentVariables.Remove('__COMPAT_LAYER')
    $run = [Diagnostics.Process]::Start($start)
    $chatter = $run.StandardError.ReadToEndAsync()   # read as it comes, so a full pipe cannot stall Edge
    $dom = $run.StandardOutput.ReadToEnd()
    $run.WaitForExit()
} finally {
    Remove-Item $tmp -ErrorAction SilentlyContinue
}

$images = @{}
foreach ($m in [regex]::Matches($dom, 'ICON (\d+) (\S+) (\S+)')) {
    $images[[int]$m.Groups[1].Value] = @{
        Rgba = [Convert]::FromBase64String($m.Groups[2].Value)
        Png  = [Convert]::FromBase64String($m.Groups[3].Value)
    }
}
foreach ($s in $sizes) { if (-not $images.ContainsKey($s)) { throw "Edge did not draw the $s pixel size." } }

# One size as an icon bitmap: a header, the pixels bottom row first as BGRA,
# then a 1-bit mask that marks the fully transparent pixels.
function New-IconBitmap([int]$s, [byte[]]$rgba) {
    $maskRow = [int][Math]::Ceiling($s / 32) * 4
    $bytes = New-Object byte[] (40 + $s * $s * 4 + $maskRow * $s)
    [BitConverter]::GetBytes([int]40).CopyTo($bytes, 0)
    [BitConverter]::GetBytes([int]$s).CopyTo($bytes, 4)
    [BitConverter]::GetBytes([int]($s * 2)).CopyTo($bytes, 8)   # the picture and the mask
    [BitConverter]::GetBytes([int16]1).CopyTo($bytes, 12)
    [BitConverter]::GetBytes([int16]32).CopyTo($bytes, 14)
    $at = 40
    $mask = 40 + $s * $s * 4
    for ($y = $s - 1; $y -ge 0; $y--) {
        for ($x = 0; $x -lt $s; $x++) {
            $i = ($y * $s + $x) * 4
            $bytes[$at] = $rgba[$i + 2]; $bytes[$at + 1] = $rgba[$i + 1]; $bytes[$at + 2] = $rgba[$i]; $bytes[$at + 3] = $rgba[$i + 3]
            $at += 4
            if ($rgba[$i + 3] -eq 0) {
                $bit = $mask + ($x -shr 3)
                $bytes[$bit] = $bytes[$bit] -bor (0x80 -shr ($x -band 7))
            }
        }
        $mask += $maskRow
    }
    return ,$bytes
}

$data = foreach ($s in $sizes) {
    if ($s -ge 256) { ,$images[$s].Png } else { ,(New-IconBitmap $s $images[$s].Rgba) }
}

$out = New-Object IO.MemoryStream
$w = New-Object IO.BinaryWriter $out
$w.Write([int16]0); $w.Write([int16]1); $w.Write([int16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($n = 0; $n -lt $sizes.Count; $n++) {
    $side = [byte]($sizes[$n] % 256)   # 0 stands for 256
    $w.Write($side); $w.Write($side); $w.Write([byte]0); $w.Write([byte]0)
    $w.Write([int16]1); $w.Write([int16]32)
    $w.Write([int]$data[$n].Length); $w.Write([int]$offset)
    $offset += $data[$n].Length
}
foreach ($d in $data) { $w.Write([byte[]]$d) }
$w.Flush()
[IO.File]::WriteAllBytes($ico, $out.ToArray())
"Wrote $ico ($($out.Length) bytes; sizes $($sizes -join ', '))"

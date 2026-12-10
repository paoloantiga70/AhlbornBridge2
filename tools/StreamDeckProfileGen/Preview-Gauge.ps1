# Preview generator for the encoder gauge SVG (mirrors BuildGaugeSvg in AhlbornBridgeSD.cpp)
param([int[]]$Values = @(0,25,40,75,100), [string]$OutDir = "$PSScriptRoot\preview")

$cx=100.0; $cy=52.0; $r=38.0; $startDeg=135.0; $sweepDeg=270.0; $pi=[Math]::PI
function P([double]$deg){ $rad=$deg*$pi/180.0; "{0:F2} {1:F2}" -f ($cx+$r*[Math]::Cos($rad)), ($cy+$r*[Math]::Sin($rad)) }

New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
foreach($value in $Values){
	$v=[Math]::Max(0,[Math]::Min(100,$value))
	$endDeg=$startDeg+$sweepDeg
	$valDeg=$startDeg+$sweepDeg*($v/100.0)
	$track="M $(P $startDeg) A $([int]$r) $([int]$r) 0 1 1 $(P $endDeg)"
	$largeVal= if($sweepDeg*($v/100.0) -gt 180.0){"1"}else{"0"}
	$filled="M $(P $startDeg) A $([int]$r) $([int]$r) 0 $largeVal 1 $(P $valDeg)"
	$ticks=""
	foreach($m in 0,25,50,75,100){
		$deg=$startDeg+$sweepDeg*($m/100.0); $rad=$deg*$pi/180.0
		$ux=[Math]::Cos($rad); $uy=[Math]::Sin($rad)
		$t1x=$cx+($r-9.0)*$ux; $t1y=$cy+($r-9.0)*$uy; $t2x=$cx+($r+9.0)*$ux; $t2y=$cy+($r+9.0)*$uy
		$ticks+="<line x1='{0:F2}' y1='{1:F2}' x2='{2:F2}' y2='{3:F2}' stroke='#6b7480' stroke-width='2'/>" -f $t1x,$t1y,$t2x,$t2y
		$lx=$cx+($r-16.0)*$ux; $ly=$cy+($r-16.0)*$uy+4.0
		$ticks+="<text x='{0:F2}' y='{1:F2}' font-family='Arial' font-size='12' fill='#c7ced6' text-anchor='middle'>{2}</text>" -f $lx,$ly,$m
	}
	$svg="<svg width='200' height='100' xmlns='http://www.w3.org/2000/svg'>"
	$svg+="<rect width='200' height='100' fill='#0f1115'/>"
	$svg+="<path d='$track' fill='none' stroke='#2a2f37' stroke-width='12' stroke-linecap='round'/>"
	if($v -gt 0){ $svg+="<path d='$filled' fill='none' stroke='#21c25a' stroke-width='12' stroke-linecap='round'/>" }
	$svg+=$ticks
	$svg+="<text x='100' y='62' font-family='Arial' font-size='26' fill='#e6edf3' text-anchor='middle' font-weight='bold'>$v</text>"
	$svg+="</svg>"
	$path=Join-Path $OutDir ("gauge_{0}.svg" -f $v)
	[System.IO.File]::WriteAllText($path,$svg,(New-Object System.Text.UTF8Encoding($false)))
	Write-Host "Wrote $path"
}

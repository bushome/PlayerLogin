param(
    [Parameter(Mandatory = $true)][string]$Manifest,
    [Parameter(Mandatory = $true)][string]$Output,
    [Parameter(Mandatory = $true)][string]$TargetName,
    [Parameter(Mandatory = $true)][ValidateSet('ASA', 'ASE')][string]$Platform
)
$ErrorActionPreference = 'Stop'
$raw = [IO.File]::ReadAllText($Manifest)
$info = ConvertFrom-Json -InputObject $raw
# Retain the spelling of numeric JSON versions (e.g. 3.06 and 1.10).
$match = [regex]::Match($raw, '(?i)"Version"\s*:\s*(?:"(?<version>[0-9]+(?:\.[0-9]+){0,3})"|(?<version>[0-9]+(?:\.[0-9]+){0,3}))\s*(?=[,}])')
if (!$match.Success -or $null -eq $info.Version) {
    throw "Invalid or missing Version in $Manifest; expected one to four decimal components."
}
$version = $match.Groups['version'].Value
$parts = @($version.Split('.'))
foreach ($part in $parts) {
    if ([long]$part -gt 65535) { throw "Version component exceeds 65535 in $Manifest." }
}
while ($parts.Count -lt 4) { $parts += '0' }
$fixedVersion = ($parts | ForEach-Object { [int]$_ }) -join ','
$fileVersion = $parts -join '.'
$game = if ($Platform -eq 'ASA') { 'ARK: Survival Ascended' } else { 'ARK: Survival Evolved' }
$fullName = if ($info.FullName) { [string]$info.FullName } else { $TargetName }
# RC strings escape quotes by doubling them; use a Unicode source file.
function Escape-RcString([string]$Value) {
    return $Value.Replace('\', '\\').Replace('"', '""').Replace("`r", ' ').Replace("`n", ' ').Replace("`t", ' ')
}
$description = Escape-RcString "$fullName ($Platform)"
$comments = Escape-RcString ([string]$info.Description)
$filename = Escape-RcString "$TargetName.dll"
$internalName = Escape-RcString $TargetName
$resource = @"
#include <winver.h>

1 VERSIONINFO
 FILEVERSION $fixedVersion
 PRODUCTVERSION $fixedVersion
 FILEFLAGSMASK VS_FFI_FILEFLAGSMASK
 FILEFLAGS 0
 FILEOS VOS_NT_WINDOWS32
 FILETYPE VFT_DLL
 FILESUBTYPE 0
BEGIN
    BLOCK "StringFileInfo"
    BEGIN
        BLOCK "040904b0"
        BEGIN
            VALUE "FileDescription", "$description"
            VALUE "FileVersion", "$fileVersion"
            VALUE "InternalName", "$internalName"
            VALUE "OriginalFilename", "$filename"
            VALUE "ProductName", "$game - $Platform Plugins"
            VALUE "ProductVersion", "$version"
            VALUE "Comments", "$comments"
        END
    END
    BLOCK "VarFileInfo"
    BEGIN
        VALUE "Translation", 0x0409, 1200
    END
END
"@
$directory = [IO.Path]::GetDirectoryName($Output)
[IO.Directory]::CreateDirectory($directory) | Out-Null
# Leave the resource timestamp untouched when its contents are unchanged.
if (!(Test-Path -LiteralPath $Output) -or [IO.File]::ReadAllText($Output) -cne $resource) {
    [IO.File]::WriteAllText($Output, $resource, [Text.Encoding]::Unicode)
}

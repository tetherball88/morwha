[CmdletBinding()]
param(
    [ValidateSet('all', 'configs', 'env', 's1', 's2', 's3', 's4', 's5')]
    [string]$Scenario = 'all',

    [string]$ExpectSetup = 'auto',

    [string]$DumpsDir = '',

    [string]$LogPath = '',

    [string]$RepoRoot = '',

    [string]$ReportPath = '',

    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'

function Resolve-RepoRootPath {
    param([string]$ExplicitRoot)
    if (-not [string]::IsNullOrWhiteSpace($ExplicitRoot)) {
        return [System.IO.Path]::GetFullPath($ExplicitRoot)
    }
    return [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
}

function Read-Utf8Strict {
    param([Parameter(Mandatory = $true)][string]$FilePath)
    $fs = [System.IO.File]::Open(
        $FilePath,
        [System.IO.FileMode]::Open,
        [System.IO.FileAccess]::Read,
        [System.IO.FileShare]::ReadWrite
    )
    try {
        $ms = New-Object System.IO.MemoryStream
        try {
            $fs.CopyTo($ms)
            $bytes = $ms.ToArray()
        } finally {
            $ms.Dispose()
        }
    } finally {
        $fs.Dispose()
    }
    $utf8Strict = New-Object System.Text.UTF8Encoding($false, $true)
    $text = $utf8Strict.GetString($bytes)
    if ($text.Length -gt 0 -and [int][char]$text[0] -eq 0xFEFF) {
        $text = $text.Substring(1)
    }
    return $text
}

function New-CheckState {
    return [pscustomobject]@{
        Passed   = 0
        Failed   = 0
        Warnings = 0
        Records  = New-Object System.Collections.Generic.List[object]
    }
}

function Add-Check {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$Group,
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][bool]$Ok,
        [string]$Detail = ''
    )
    if ($Ok) {
        $State.Passed++
        $status = 'PASS'
    } else {
        $State.Failed++
        $status = 'FAIL'
    }
    $State.Records.Add([pscustomobject]@{
        Group  = $Group
        Name   = $Name
        Status = $status
        Detail = $Detail
    }) | Out-Null
}

function Find-LatestMorwhaDumpByTag {
    param(
        [Parameter(Mandatory = $true)][string]$Dir,
        [Parameter(Mandatory = $true)][string]$Tag
    )
    if (-not (Test-Path -LiteralPath $Dir -PathType Container)) {
        return $null
    }
    $pattern = "morwha_dump_${Tag}_*.json"
    $matches = @(Get-ChildItem -LiteralPath $Dir -Filter $pattern -File | Sort-Object LastWriteTimeUtc, Name -Descending)
    if ($matches.Count -eq 0) {
        return $null
    }
    $file = $matches[0]
    $json = (Read-Utf8Strict -FilePath $file.FullName) | ConvertFrom-Json
    return [pscustomobject]@{
        Path = $file.FullName
        Name = $file.Name
        Data = $json
    }
}

function Find-ActorProbeBySlotKey {
    param(
        [Parameter(Mandatory = $true)]$DumpData,
        [Parameter(Mandatory = $true)][string]$SlotKey
    )
    if ($null -eq $DumpData -or $null -eq $DumpData.engineProbe) {
        return $null
    }
    foreach ($a in @($DumpData.engineProbe.actors)) {
        if ($null -ne $a -and [string]$a.slotKey -eq $SlotKey) {
            return $a
        }
    }
    return $null
}

function Find-RegistrySpecBySlotKey {
    param(
        [Parameter(Mandatory = $true)]$DumpData,
        [Parameter(Mandatory = $true)][string]$SlotKey
    )
    if ($null -eq $DumpData) {
        return $null
    }
    foreach ($s in @($DumpData.registrySpecs)) {
        if ($null -ne $s -and [string]$s.slotKey -eq $SlotKey) {
            return $s
        }
    }
    return $null
}

function Find-ActiveLinkBySlotKey {
    param(
        [Parameter(Mandatory = $true)]$DumpData,
        [Parameter(Mandatory = $true)][string]$SlotKey
    )
    if ($null -eq $DumpData) {
        return $null
    }
    foreach ($lk in @($DumpData.activeLinks)) {
        if ($null -ne $lk -and [string]$lk.slotKey -eq $SlotKey) {
            return $lk
        }
    }
    return $null
}

function Parse-ExpectSetupTags {
    param([string]$RawExpectSetup)
    $tags = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrWhiteSpace($RawExpectSetup)) {
        $tags.Add('auto') | Out-Null
        return $tags
    }
    foreach ($part in ($RawExpectSetup -split '[,;\s]+')) {
        $t = $part.Trim().ToLowerInvariant()
        if ($t.Length -gt 0 -and -not $tags.Contains($t)) {
            $tags.Add($t) | Out-Null
        }
    }
    if ($tags.Count -eq 0) {
        $tags.Add('auto') | Out-Null
    }
    return $tags
}

function Test-ShippedMorwhaConfigs {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$RootPath
    )
    $grp = 'Configs'

    # 1. Version parity (CMakeLists.txt vs SKSE/Plugins/MORWHA/version.txt)
    $cmakeFile = Join-Path $RootPath 'SKSE_Source\CMakeLists.txt'
    $verFile = Join-Path $RootPath 'SKSE\Plugins\MORWHA\version.txt'
    $cmakeExists = Test-Path -LiteralPath $cmakeFile -PathType Leaf
    $verExists = Test-Path -LiteralPath $verFile -PathType Leaf
    Add-Check -State $State -Group $grp -Name 'CMakeLists.txt & version.txt present' -Ok ($cmakeExists -and $verExists)
    if ($cmakeExists -and $verExists) {
        $cmakeText = Read-Utf8Strict -FilePath $cmakeFile
        $verText = (Read-Utf8Strict -FilePath $verFile).Trim()
        $cmakeVer = ''
        if ($cmakeText -match 'project\s*\(\s*MORWHA\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
            $cmakeVer = $Matches[1]
        }
        Add-Check -State $State -Group $grp -Name 'version.txt matches CMake project version' `
            -Ok ($cmakeVer.Length -gt 0 -and $verText -eq $cmakeVer) `
            -Detail "version.txt='$verText', cmake='$cmakeVer'"
    }

    # 2. ChimeraAccessories/*.json manifests
    $accDir = Join-Path $RootPath 'SKSE\Plugins\MORWHA\ChimeraAccessories'
    $accExists = Test-Path -LiteralPath $accDir -PathType Container
    Add-Check -State $State -Group $grp -Name 'ChimeraAccessories directory present' -Ok $accExists
    if ($accExists) {
        $accFiles = @(Get-ChildItem -LiteralPath $accDir -Filter '*.json' -File)
        Add-Check -State $State -Group $grp -Name 'ChimeraAccessories has >= 1 manifest' -Ok ($accFiles.Count -ge 1) -Detail "count=$($accFiles.Count)"
        $validLineages = @('HumanoidKhajiit', 'HumanoidArgonian', 'AnyChimera')
        $validSlots = @('HeadPart', 'SkinArmorAddon')
        $validSexes = @('Any', 'Male', 'Female')

        foreach ($af in $accFiles) {
            $parseOk = $false
            $schemaOk = $false
            $detail = ''
            try {
                $obj = (Read-Utf8Strict -FilePath $af.FullName) | ConvertFrom-Json
                $parseOk = $true
                $pluginName = [string]$obj.plugin
                $isEsl = $pluginName.ToLowerInvariant().EndsWith('.esl')
                $maxLocal = if ($isEsl) { 0xFFF } else { 0xFFFFFF }
                $entries = @($obj.entries)
                $schemaOk = (
                    [int]$obj.schemaVersion -eq 1 -and
                    $pluginName -match '\.(esp|esm|esl)$' -and
                    $null -ne $obj.requiresSkee64 -and
                    $entries.Count -ge 1 -and
                    $entries.Count -le 256
                )
                foreach ($e in $entries) {
                    if (-not $schemaOk) { break }
                    $lin = [string]$e.lineage
                    $sk = [string]$e.slotKind
                    $sx = [string]$e.sex
                    $lidStr = [string]$e.localId
                    if ($validLineages -notcontains $lin -or
                        $validSlots -notcontains $sk -or
                        $validSexes -notcontains $sx -or
                        $lidStr -notmatch '^0[xX]([0-9A-Fa-f]{1,6})$') {
                        $schemaOk = $false
                        $detail = "Invalid entry in $($af.Name): lineage='$lin', slotKind='$sk', sex='$sx', localId='$lidStr'"
                        break
                    }
                    $lidVal = [Convert]::ToUInt32($Matches[1], 16)
                    if ($lidVal -eq 0 -or $lidVal -gt $maxLocal) {
                        $schemaOk = $false
                        $detail = "Out-of-range localId '$lidStr' for plugin '$pluginName'"
                        break
                    }
                }
            } catch {
                $detail = $_.Exception.Message
            }
            Add-Check -State $State -Group $grp -Name "Manifest valid: $($af.Name)" -Ok ($parseOk -and $schemaOk) -Detail $detail
        }
    }

    # 3. FaceAnchors/**/*.jslot slider-only presets
    $ancDir = Join-Path $RootPath 'SKSE\Plugins\MORWHA\FaceAnchors'
    $ancExists = Test-Path -LiteralPath $ancDir -PathType Container
    Add-Check -State $State -Group $grp -Name 'FaceAnchors directory present' -Ok $ancExists
    if ($ancExists) {
        $fAnchors = @(Get-ChildItem -LiteralPath (Join-Path $ancDir 'humanoid\female') -Filter '*.jslot' -File -ErrorAction SilentlyContinue)
        $mAnchors = @(Get-ChildItem -LiteralPath (Join-Path $ancDir 'humanoid\male') -Filter '*.jslot' -File -ErrorAction SilentlyContinue)
        Add-Check -State $State -Group $grp -Name 'FaceAnchors female & male pools populated' `
            -Ok ($fAnchors.Count -ge 4 -and $mAnchors.Count -ge 4) `
            -Detail "female=$($fAnchors.Count), male=$($mAnchors.Count)"

        $allAnchorValid = $true
        $badAnchorDetail = ''
        foreach ($jf in @($fAnchors + $mAnchors)) {
            try {
                $j = (Read-Utf8Strict -FilePath $jf.FullName) | ConvertFrom-Json
                $morphArr = @($j.morphs.default.morphs)
                $presetArr = @($j.morphs.default.presets)
                $sculptArr = @($j.morphs.sculpt)
                if ($morphArr.Count -ne 19 -or $presetArr.Count -ne 4 -or $sculptArr.Count -ne 0) {
                    $allAnchorValid = $false
                    $badAnchorDetail = "$($jf.Name): morphs=$($morphArr.Count), presets=$($presetArr.Count), sculpt=$($sculptArr.Count)"
                    break
                }
            } catch {
                $allAnchorValid = $false
                $badAnchorDetail = "$($jf.Name): $($_.Exception.Message)"
                break
            }
        }
        Add-Check -State $State -Group $grp -Name 'All FaceAnchor .jslot files are valid 19-slider presets' `
            -Ok $allAnchorValid -Detail $badAnchorDetail
    }

    # 4. SkinStencils/*.mrst (adult + both child_van and child_rsc setups)
    $stDir = Join-Path $RootPath 'SKSE\Plugins\MORWHA\SkinStencils'
    $stExists = Test-Path -LiteralPath $stDir -PathType Container
    Add-Check -State $State -Group $grp -Name 'SkinStencils directory present' -Ok $stExists
    if ($stExists) {
        $mrstFiles = @(Get-ChildItem -LiteralPath $stDir -Filter '*.mrst' -File)
        Add-Check -State $State -Group $grp -Name 'SkinStencils populated (>= 60 .mrst files)' `
            -Ok ($mrstFiles.Count -ge 60) -Detail "count=$($mrstFiles.Count)"

        $nonEmptyAll = $true
        foreach ($mf in $mrstFiles) {
            if ($mf.Length -lt 64) {
                $nonEmptyAll = $false
                break
            }
        }
        Add-Check -State $State -Group $grp -Name 'All .mrst stencils >= 64 bytes' -Ok $nonEmptyAll

        $requiredChildPrefixes = @(
            'hum_child_van_face_',
            'hum_child_van_body_',
            'hum_child_van_hands_',
            'hum_child_rsc_face_',
            'hum_child_rsc_f_body_',
            'hum_child_rsc_m_body_',
            'hum_child_rsc_hands_'
        )
        $kinds = @('fur_tabby', 'fur_spotted', 'lizard_pebble', 'lizard_keeled')
        $missingChildStencils = New-Object System.Collections.Generic.List[string]
        foreach ($pfx in $requiredChildPrefixes) {
            foreach ($k in $kinds) {
                $expectedName = "${pfx}${k}.mrst"
                if (-not (Test-Path -LiteralPath (Join-Path $stDir $expectedName) -PathType Leaf)) {
                    $missingChildStencils.Add($expectedName) | Out-Null
                }
            }
        }
        Add-Check -State $State -Group $grp -Name 'Complete ChildVanilla & ChildRsc .mrst stencil coverage (28 files)' `
            -Ok ($missingChildStencils.Count -eq 0) `
            -Detail $(if ($missingChildStencils.Count -gt 0) { "Missing: $($missingChildStencils -join ', ')" } else { '28/28 present' })
    }
}

function Test-SetupMatrixAndExpectations {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)]$DumpData,
        [Parameter(Mandatory = $true)][string]$SourceTag,
        [Parameter(Mandatory = $true)]$ExpectTags
    )
    $grp = "Setup[$SourceTag]"
    $sm = $DumpData.setupMatrix
    Add-Check -State $State -Group $grp -Name 'setupMatrix present' -Ok ($null -ne $sm)
    if ($null -eq $sm) { return }

    $cs = $sm.childSetup
    $as = $sm.adultSetup
    $chs = $sm.chimeraSetup

    Add-Check -State $State -Group $grp -Name 'DPF.esp available & coordinator ready' `
        -Ok ([bool]$DumpData.meta.coordinatorReady -and [bool]$as.dpfAvailable)
    Add-Check -State $State -Group $grp -Name 'ChildRaceCatalog initialized with >= 1 Man child race' `
        -Ok ([bool]$cs.initialized -and [int]$cs.installedChildRaceCount -ge 1 -and [int]$cs.manChildRaceCount -ge 1) `
        -Detail "total=$($cs.installedChildRaceCount), Man=$($cs.manChildRaceCount), Mer=$($cs.merChildRaceCount), Beast=$($cs.beastChildRaceCount)"

    $regime = [string]$cs.detectedRegime
    $validRegimes = @('vanilla_static', 'tk_or_simple_morphable', 'rs_children', 'rs_children_hph')
    Add-Check -State $State -Group $grp -Name 'Detected child regime is structurally recognized' `
        -Ok ($validRegimes -contains $regime) -Detail "regime='$regime'"

    if ($regime -in @('rs_children', 'rs_children_hph')) {
        $rscConsistent = (
            [string]$cs.childUvFamilyFemale -eq 'rsc' -or
            [string]$cs.childUvFamilyMale -eq 'rsc' -or
            [bool]$cs.faceUsesModelSpaceNormalsFemale -or
            [bool]$cs.faceUsesModelSpaceNormalsMale
        )
        Add-Check -State $State -Group $grp -Name 'RS Children regime matches rsc UV / MSN normals' -Ok $rscConsistent
        if ($regime -eq 'rs_children_hph') {
            Add-Check -State $State -Group $grp -Name 'RS Children HPH regime has childHighPolyHeadIndexed=true' `
                -Ok ([bool]$cs.childHighPolyHeadIndexed)
        }
    } elseif ($regime -eq 'tk_or_simple_morphable') {
        Add-Check -State $State -Group $grp -Name 'TK/Simple regime has van UV & >= 1 dynamicChargenTri race' `
            -Ok ([string]$cs.childUvFamilyFemale -eq 'van' -and [int]$cs.dynamicChargenTriRaceCount -ge 1)
    } elseif ($regime -eq 'vanilla_static') {
        Add-Check -State $State -Group $grp -Name 'Vanilla child regime has van UV & tangent normals' `
            -Ok ([string]$cs.childUvFamilyFemale -eq 'van' -and -not [bool]$cs.faceUsesModelSpaceNormalsFemale)
    }

    foreach ($tag in $ExpectTags) {
        switch ($tag) {
            'auto' { }
            'vanilla-children' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[vanilla-children]' `
                    -Ok ($regime -eq 'vanilla_static' -and [string]$cs.childUvFamilyFemale -eq 'van') `
                    -Detail "actual regime='$regime', uv='$($cs.childUvFamilyFemale)'"
            }
            { $_ -in @('tk-children', 'simple-children') } {
                Add-Check -State $State -Group $grp -Name "ExpectSetup[$tag]" `
                    -Ok ($regime -eq 'tk_or_simple_morphable' -and [string]$cs.childUvFamilyFemale -eq 'van' -and [int]$cs.dynamicChargenTriRaceCount -ge 1) `
                    -Detail "actual regime='$regime', uv='$($cs.childUvFamilyFemale)', dynTri=$($cs.dynamicChargenTriRaceCount)"
            }
            'rs-children' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[rs-children]' `
                    -Ok ($regime -in @('rs_children', 'rs_children_hph') -and [string]$cs.childUvFamilyFemale -eq 'rsc' -and [bool]$cs.faceUsesModelSpaceNormalsFemale) `
                    -Detail "actual regime='$regime', uv='$($cs.childUvFamilyFemale)', msn=$($cs.faceUsesModelSpaceNormalsFemale)"
            }
            'rs-children-hph' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[rs-children-hph]' `
                    -Ok ($regime -eq 'rs_children_hph' -and [bool]$cs.childHighPolyHeadIndexed) `
                    -Detail "actual regime='$regime', childHPH=$($cs.childHighPolyHeadIndexed)"
            }
            { $_ -in @('kidmer', 'mer-children') } {
                Add-Check -State $State -Group $grp -Name "ExpectSetup[$tag]" `
                    -Ok ([bool]$cs.hasMerChildPack -and [int]$cs.merChildRaceCount -ge 1) `
                    -Detail "hasMerChildPack=$($cs.hasMerChildPack), count=$($cs.merChildRaceCount)"
            }
            { $_ -in @('beasthhbb', 'beast-children') } {
                Add-Check -State $State -Group $grp -Name "ExpectSetup[$tag]" `
                    -Ok ([bool]$cs.hasBeastChildPack -and [int]$cs.beastChildRaceCount -ge 1) `
                    -Detail "hasBeastChildPack=$($cs.hasBeastChildPack), count=$($cs.beastChildRaceCount)"
            }
            'rs-elven-beast' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[rs-elven-beast]' `
                    -Ok ([string]$cs.childUvFamilyFemale -eq 'rsc' -and [bool]$cs.hasMerChildPack -and [bool]$cs.hasBeastChildPack) `
                    -Detail "uv='$($cs.childUvFamilyFemale)', mer=$($cs.hasMerChildPack), beast=$($cs.hasBeastChildPack)"
            }
            'no-mer-beast-children' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[no-mer-beast-children]' `
                    -Ok ((-not [bool]$cs.hasMerChildPack) -and (-not [bool]$cs.hasBeastChildPack)) `
                    -Detail "mer=$($cs.hasMerChildPack), beast=$($cs.hasBeastChildPack)"
            }
            'hph-adult' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[hph-adult]' `
                    -Ok ([bool]$as.highPolyHeadIndexed) -Detail "highPolyHeadIndexed=$($as.highPolyHeadIndexed)"
            }
            'vanilla-adult' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[vanilla-adult]' `
                    -Ok (-not [bool]$as.highPolyHeadIndexed) -Detail "highPolyHeadIndexed=$($as.highPolyHeadIndexed)"
            }
            'chimera-tier2' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[chimera-tier2]' `
                    -Ok ([int]$chs.discoveredStencilCount -gt 0 -and [bool]$chs.adultHybridFurReady -and [bool]$chs.adultHybridScaleReady) `
                    -Detail "stencils=$($chs.discoveredStencilCount), fur=$($chs.adultHybridFurReady), scale=$($chs.adultHybridScaleReady)"
            }
            'chimera-tier1' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[chimera-tier1]' `
                    -Ok ([string]$chs.configuredTierName -eq 'tier1') `
                    -Detail "configuredTierName='$($chs.configuredTierName)'"
            }
            'smp' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[smp]' `
                    -Ok ([bool]$as.hdtSmpLoaded) -Detail "hdtSmpLoaded=$($as.hdtSmpLoaded)"
            }
            'no-smp' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[no-smp]' `
                    -Ok (-not [bool]$as.hdtSmpLoaded) -Detail "hdtSmpLoaded=$($as.hdtSmpLoaded)"
            }
            'tng' {
                Add-Check -State $State -Group $grp -Name 'ExpectSetup[tng]' `
                    -Ok ([bool]$as.tngKeywordsLoaded) -Detail "tngKeywordsLoaded=$($as.tngKeywordsLoaded)"
            }
            default {
                Add-Check -State $State -Group $grp -Name "Recognized -ExpectSetup tag '$tag'" -Ok $false `
                    -Detail "Unknown setup tag '$tag'"
            }
        }
    }
}

function Test-MortalActorStructuralInvariants {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$Group,
        [Parameter(Mandatory = $true)]$DumpData,
        [Parameter(Mandatory = $true)]$ActorProbe,
        [string]$Label = ''
    )
    $key = if ($Label.Length -gt 0) { "$Label ($($ActorProbe.slotKey))" } else { [string]$ActorProbe.slotKey }
    $ni = $ActorProbe.npcInvariants
    $si = $ActorProbe.skinAndOutfitInvariants
    $s3 = $ActorProbe.scene3dInvariants
    $spec = Find-RegistrySpecBySlotKey -DumpData $DumpData -SlotKey ([string]$ActorProbe.slotKey)
    $as = $DumpData.setupMatrix.adultSetup
    $cs = $DumpData.setupMatrix.childSetup
    $chs = $DumpData.setupMatrix.chimeraSetup

    Add-Check -State $State -Group $Group -Name "${key}: DPF.esp TESNPC & registry spec resolved" `
        -Ok ([bool]$ActorProbe.actorResolved -and
             [bool]$ActorProbe.baseNpcResolved -and
             ([string]$ActorProbe.baseSourcePlugin).ToLowerInvariant() -eq 'dpf.esp' -and
             [bool]$ActorProbe.hasMatchedRegistrySpec) `
        -Detail "plugin='$($ActorProbe.baseSourcePlugin)', actor=$($ActorProbe.actorFormId), base=$($ActorProbe.baseNpcFormId)"

    Add-Check -State $State -Group $Group -Name "${key}: TESNPC core flags & FaceData/tint invariants" `
        -Ok ([bool]$ni.faceNpcIsNull -and
             (-not [bool]$ni.isRespawnFlagSet) -and
             (-not [bool]$ni.isDeleted) -and
             (-not [bool]$ni.isDisabled) -and
             [bool]$ni.facePartUnknownIsSentinel -and
             [bool]$ni.facePartsNonNegativeOrSentinel -and
             [bool]$ni.allTintIndicesValidForRaceSex -and
             [int]$ni.maxTintInterpolationValue -le 100 -and
             [bool]$ni.voiceMatchesSex) `
        -Detail "faceNpcNull=$($ni.faceNpcIsNull), respawn=$($ni.isRespawnFlagSet), unkSentinel=$($ni.facePartUnknownIsSentinel), tintsValid=$($ni.allTintIndicesValidForRaceSex), maxTint=$($ni.maxTintInterpolationValue), voiceSex=$($ni.voiceMatchesSex)"

    $smpGateOk = ([bool]$as.hdtSmpLoaded) -or (-not [bool]$ni.hasSmpHairHeadPart)
    $scarGateOk = ([bool]$chs.allowScars) -or (-not [bool]$ni.hasScarHeadPart)
    Add-Check -State $State -Group $Group -Name "${key}: HeadPart topology parity & SMP/scar gates" `
        -Ok ([bool]$ni.headPartTopologyConsistent -and [int]$ni.headPartCount -ge 5 -and $smpGateOk -and $scarGateOk) `
        -Detail "topoOk=$($ni.headPartTopologyConsistent) [$($ni.headPartTopologyNote)], parts=$($ni.headPartCount), smpOk=$smpGateOk, scarOk=$scarGateOk"

    Add-Check -State $State -Group $Group -Name "${key}: Live 3D BSFaceGenNiNode, finite bounds, VFS textures & cloned NiProperty" `
        -Ok ([bool]$s3.is3DLoaded -and
             [bool]$s3.hasFaceGenNode -and
             (-not [bool]$s3.hasPending3dSync) -and
             [int]$s3.geometryCount -ge 3 -and
             [bool]$s3.allGeometriesFiniteBounds -and
             [int]$s3.missingVfsDiffuseCount -eq 0 -and
             [int]$s3.missingVfsNormalCount -eq 0 -and
             [int]$s3.sharedUnclonedTintedShaderCount -eq 0) `
        -Detail "3d=$($s3.is3DLoaded), faceNode=$($s3.hasFaceGenNode), pendingSync=$($s3.hasPending3dSync), geoms=$($s3.geometryCount), finite=$($s3.allGeometriesFiniteBounds), missDiff=$($s3.missingVfsDiffuseCount), missNorm=$($s3.missingVfsNormalCount), sharedShader=$($s3.sharedUnclonedTintedShaderCount)"

    $hasAnyTailEquip = ([bool]$si.skinHasTailAddon -or [bool]$si.wornHasTailArmor)
    $tailBoneGateOk = (-not $hasAnyTailEquip) -or ([bool]$s3.skeletonHasTailBone01)
    $dormantHybridTailClean = $true
    if ([string]$ActorProbe.raceMacroGroup -ne 'Beast' -and
        $null -ne $spec -and
        [int]$spec.beastTailKind -eq 0) {
        $dormantHybridTailClean = (-not [bool]$si.skinHasTailAddon -and -not [bool]$si.wornHasTailArmor)
    }
    Add-Check -State $State -Group $Group -Name "${key}: Effective skin & TailBone01 <-> kTail parity" `
        -Ok ([bool]$si.hasEffectiveSkin -and $tailBoneGateOk -and $dormantHybridTailClean) `
        -Detail "hasSkin=$($si.hasEffectiveSkin), tailEquip=$hasAnyTailEquip, skelTail01=$($s3.skeletonHasTailBone01), dormantTailClean=$dormantHybridTailClean"

    if ([bool]$ActorProbe.isChildRace) {
        $w = [double]$ni.weight
        $weightOk = ($w -ge 24.99 -and $w -le 65.01)
        $tngNpcOk = (-not [bool]$as.tngKeywordsLoaded) -or ([bool]$ni.hasTngIgnored -and [bool]$ni.hasTngExcluded)
        $tngSkinOk = (-not [bool]$as.tngKeywordsLoaded) -or (-not [bool]$si.isRuntimeHybridSkin) -or ([bool]$si.skinHasTngIgnored)
        Add-Check -State $State -Group $Group -Name "${key}: Child safety (weight [25..65], 0 scars, 0 Slot 52, TNG guards, outfit neck-seam)" `
            -Ok ($weightOk -and
                 (-not [bool]$ni.hasScarHeadPart) -and
                 (-not [bool]$ni.hasForbiddenAdultTngKeyword) -and
                 (-not [bool]$si.skinHasSlot52Addon) -and
                 (-not [bool]$si.wornHasSlot52Armor) -and
                 [bool]$si.childOutfitFamilyMatchesChildUv -and
                 $tngNpcOk -and
                 $tngSkinOk) `
            -Detail "weight=$w, scar=$($ni.hasScarHeadPart), slot52=$($si.skinHasSlot52Addon)/$($si.wornHasSlot52Armor), tngNpc=$tngNpcOk, tngSkin=$tngSkinOk, outfitOk=$($si.childOutfitFamilyMatchesChildUv) [$($si.childOutfitInspectNote)]"

        $regime = [string]$cs.detectedRegime
        $fv = [int]$ni.faceMeshVertexCount
        if ($regime -eq 'rs_children' -and [string]$ActorProbe.raceMacroGroup -eq 'Man') {
            Add-Check -State $State -Group $Group -Name "${key}: RS Children base human head mesh topology (< 2000v)" `
                -Ok ($fv -gt 0 -and $fv -lt 2000) -Detail "faceMeshVertexCount=$fv"
        } elseif ($regime -in @('tk_or_simple_morphable', 'vanilla_static') -and [string]$ActorProbe.raceMacroGroup -eq 'Man') {
            Add-Check -State $State -Group $Group -Name "${key}: Vanilla/TK human child head mesh topology (< 2000v)" `
                -Ok ($fv -gt 0 -and $fv -lt 2000) -Detail "faceMeshVertexCount=$fv"
        }
    }
}

function Test-Scenario1Adults {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$DumpsPath,
        [Parameter(Mandatory = $true)]$ExpectTags
    )
    $grp = 'S1_Adults'
    $dump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's1_adults'
    Add-Check -State $State -Group $grp -Name 'Dump s1_adults present' -Ok ($null -ne $dump)
    if ($null -eq $dump) { return $null }

    Test-SetupMatrixAndExpectations -State $State -DumpData $dump.Data -SourceTag 's1_adults' -ExpectTags $ExpectTags
    $spawns = $dump.Data.scenarioContext.spawns
    foreach ($prop in @('procYoungAdultF', 'procElderM', 'relPlayer', 'offManMer')) {
        $entry = $spawns.$prop
        $ok = ($null -ne $entry -and [bool]$entry.ok -and ([string]$entry.slotKey).Length -gt 0)
        Add-Check -State $State -Group $grp -Name "Spawn '$prop' succeeded" -Ok $ok
        if ($ok) {
            $probe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$entry.slotKey)
            Add-Check -State $State -Group $grp -Name "Probe '$prop' present & non-child race" `
                -Ok ($null -ne $probe -and (-not [bool]$probe.isChildRace))
            if ($null -ne $probe) {
                Test-MortalActorStructuralInvariants -State $State -Group $grp -DumpData $dump.Data -ActorProbe $probe -Label $prop
            }
        }
    }

    if ($null -ne $spawns.offManMer -and [bool]$spawns.offManMer.ok) {
        $mmProbe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$spawns.offManMer.slotKey)
        if ($null -ne $mmProbe) {
            Add-Check -State $State -Group $grp -Name 'Man x Mer offspring carries mixed heritage & MORWHA_* keyword' `
                -Ok ($null -ne $mmProbe.heritage -and
                     [bool]$mmProbe.heritage.isMixedHeritage -and
                     [string]$mmProbe.heritage.groupPair -eq 'ManMer' -and
                     [bool]$mmProbe.npcInvariants.hasMorwhaHeritageKeyword) `
                -Detail "groupPair='$($mmProbe.heritage.groupPair)', lore='$($mmProbe.heritage.loreName)'"
        }
    }
    return $dump.Data
}

function Test-Scenario2Chimeras {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$DumpsPath,
        [Parameter(Mandatory = $true)]$ExpectTags
    )
    $grp = 'S2_Chimeras'
    $dump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's2_chimeras'
    Add-Check -State $State -Group $grp -Name 'Dump s2_chimeras present' -Ok ($null -ne $dump)
    if ($null -eq $dump) { return $null }

    Test-SetupMatrixAndExpectations -State $State -DumpData $dump.Data -SourceTag 's2_chimeras' -ExpectTags $ExpectTags
    $spawns = $dump.Data.scenarioContext.spawns
    foreach ($prop in @('manKhajiit', 'merArgonian', 'beastCross', 'tier1Control')) {
        $entry = $spawns.$prop
        $ok = ($null -ne $entry -and [bool]$entry.ok -and ([string]$entry.slotKey).Length -gt 0)
        Add-Check -State $State -Group $grp -Name "Chimera spawn '$prop' succeeded" -Ok $ok
        if ($ok) {
            $probe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$entry.slotKey)
            Add-Check -State $State -Group $grp -Name "Probe '$prop' present" -Ok ($null -ne $probe)
            if ($null -ne $probe) {
                Test-MortalActorStructuralInvariants -State $State -Group $grp -DumpData $dump.Data -ActorProbe $probe -Label $prop
            }
        }
    }

    if ($null -ne $spawns.tier1Control -and [bool]$spawns.tier1Control.ok) {
        $t1Probe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$spawns.tier1Control.slotKey)
        if ($null -ne $t1Probe) {
            Add-Check -State $State -Group $grp -Name 'Tier-1 control uses chimeraTier=1 without hybrid skin' `
                -Ok ([int]$t1Probe.heritage.chimeraTier -eq 1 -and (-not [bool]$t1Probe.skinAndOutfitInvariants.isRuntimeHybridSkin)) `
                -Detail "tier=$($t1Probe.heritage.chimeraTier), hybridSkin=$($t1Probe.skinAndOutfitInvariants.isRuntimeHybridSkin)"
        }
    }

    $chs = $dump.Data.setupMatrix.chimeraSetup
    if ([bool]$chs.tier2KhajiitReady -and $null -ne $spawns.manKhajiit -and [bool]$spawns.manKhajiit.ok) {
        $mkProbe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$spawns.manKhajiit.slotKey)
        if ($null -ne $mkProbe) {
            Add-Check -State $State -Group $grp -Name 'Tier-2 ready Man x Khajiit achieves chimeraTier=2' `
                -Ok ([int]$mkProbe.heritage.chimeraTier -eq 2) `
                -Detail "tier=$($mkProbe.heritage.chimeraTier), lore='$($mkProbe.heritage.loreName)'"
        }
    }
    return $dump.Data
}

function Test-Scenario3Children {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$DumpsPath,
        [Parameter(Mandatory = $true)]$ExpectTags
    )
    $grp = 'S3_Children'
    $dump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's3_children'
    Add-Check -State $State -Group $grp -Name 'Dump s3_children present' -Ok ($null -ne $dump)
    if ($null -eq $dump) { return $null }

    Test-SetupMatrixAndExpectations -State $State -DumpData $dump.Data -SourceTag 's3_children' -ExpectTags $ExpectTags
    Add-Check -State $State -Group $grp -Name 'Shared third-party child race skins untouched by runtime 0xFF forms' `
        -Ok ([bool]$dump.Data.engineProbe.sharedChildRaceSkinsUntouched)

    $core = $dump.Data.scenarioContext.coreChildren
    foreach ($prop in @('humanGirl', 'humanBoy', 'chimeraKhajiitKid', 'chimeraArgonianKid')) {
        $entry = $core.$prop
        $ok = ($null -ne $entry -and [bool]$entry.ok -and ([string]$entry.slotKey).Length -gt 0)
        Add-Check -State $State -Group $grp -Name "Core child '$prop' spawned" -Ok $ok
        if ($ok) {
            $probe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$entry.slotKey)
            Add-Check -State $State -Group $grp -Name "Core child '$prop' resolved to effective child race" `
                -Ok ($null -ne $probe -and [bool]$probe.isChildRace) `
                -Detail $(if ($null -ne $probe) { "race='$($probe.raceEditorId)' ($($probe.raceMacroGroup))" } else { 'missing probe' })
            if ($null -ne $probe) {
                Test-MortalActorStructuralInvariants -State $State -Group $grp -DumpData $dump.Data -ActorProbe $probe -Label $prop
            }
        }
    }

    if ([string]$dump.Data.setupMatrix.childSetup.detectedRegime -eq 'tk_or_simple_morphable' -and
        $null -ne $core.humanGirl -and [bool]$core.humanGirl.ok) {
        $hgSpec = Find-RegistrySpecBySlotKey -DumpData $dump.Data -SlotKey ([string]$core.humanGirl.slotKey)
        if ($null -ne $hgSpec) {
            Add-Check -State $State -Group $grp -Name 'TK/Simple morphable child synthesized non-zero NAM9 sliders' `
                -Ok ([int]$hgSpec.faceMorphsNonZeroCount -ge 1) `
                -Detail "nonZeroSliders=$($hgSpec.faceMorphsNonZeroCount)"
        }
    }

    $adaptive = $dump.Data.scenarioContext.adaptiveChildAttempts
    foreach ($attemptName in @('merChild', 'orcChild', 'khajiitChild', 'argonianChild')) {
        $att = $adaptive.$attemptName
        Add-Check -State $State -Group $grp -Name "Adaptive '$attemptName' attempted & matched pack expectation without leak" `
            -Ok ($null -ne $att -and
                 [bool]$att.attempted -and
                 ([bool]$att.actualSuccess -eq [bool]$att.expectedSuccess) -and
                 (-not [bool]$att.leakedSpecOrLink)) `
            -Detail $(if ($null -ne $att) { "expected=$($att.expectedSuccess), actual=$($att.actualSuccess), leaked=$($att.leakedSpecOrLink)" } else { 'missing' })

        if ($null -ne $att -and [bool]$att.actualSuccess) {
            $aProbe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey ([string]$att.slotKey)
            Add-Check -State $State -Group $grp -Name "Adaptive '$attemptName' live child probe valid" `
                -Ok ($null -ne $aProbe -and [bool]$aProbe.isChildRace)
            if ($null -ne $aProbe) {
                Test-MortalActorStructuralInvariants -State $State -Group $grp -DumpData $dump.Data -ActorProbe $aProbe -Label $attemptName
                if ($attemptName -in @('khajiitChild', 'argonianChild')) {
                    Add-Check -State $State -Group $grp -Name "Beast child '$attemptName' has TailBone01..TailBone05 on live 3D skeleton" `
                        -Ok ([bool]$aProbe.scene3dInvariants.skeletonHasTailBone01 -and
                             [bool]$aProbe.scene3dInvariants.skeletonHasTailBone05) `
                        -Detail "tail01=$($aProbe.scene3dInvariants.skeletonHasTailBone01), tail05=$($aProbe.scene3dInvariants.skeletonHasTailBone05)"
                }
            }
        }
    }

    return $dump.Data
}

function Test-Scenario4Mutations {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$DumpsPath,
        [Parameter(Mandatory = $true)]$ExpectTags
    )
    $grp = 'S4_Mutations'
    $dump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's4_mutations'
    Add-Check -State $State -Group $grp -Name 'Dump s4_mutations present' -Ok ($null -ne $dump)
    if ($null -eq $dump) { return $null }

    Test-SetupMatrixAndExpectations -State $State -DumpData $dump.Data -SourceTag 's4_mutations' -ExpectTags $ExpectTags
    $ctx = $dump.Data.scenarioContext

    $capi = $ctx.cApiChecks
    Add-Check -State $State -Group $grp -Name 'MORWHA_PublicAPI v1 C ABI spawn, update & heritage contract' `
        -Ok ($null -ne $capi -and
             [int]$capi.apiVersion -eq 1 -and
             [bool]$capi.isReady -and
             [bool]$capi.spawnOk -and
             [bool]$capi.updateOk -and
             [bool]$capi.updatedNameMatches -and
             [bool]$capi.updatedLevelMatches -and
             [bool]$capi.updatedProtectedMatches -and
             [bool]$capi.heritageOk -and
             [bool]$capi.heritageIsMixed)

    $japi = $ctx.jsonApiChecks
    Add-Check -State $State -Group $grp -Name 'JSON spawn, update & heritage contract' `
        -Ok ($null -ne $japi -and [bool]$japi.spawnOk -and [bool]$japi.updateOk -and [bool]$japi.heritageNonEmpty)

    $rr = $ctx.partialRerollChecks
    Add-Check -State $State -Group $grp -Name 'Partial RerollPartMask preserved unmasked face morphs, race, sex & body' `
        -Ok ($null -ne $rr -and
             [bool]$rr.spawnOk -and
             [bool]$rr.rerollOk -and
             [bool]$rr.unmaskedMorphsInvariant -and
             [bool]$rr.unmaskedBodyRaceSexInvariant)

    $gu = $ctx.growUpChecks
    Add-Check -State $State -Group $grp -Name 'GrowUpMortal succeeded for both MORWHA child & external child TESNPC' `
        -Ok ($null -ne $gu -and
             [bool]$gu.morwhaKidSourceOk -and
             [bool]$gu.grownMorwhaOk -and
             [bool]$gu.externalChildFound -and
             [bool]$gu.grownExternalOk)

    foreach ($probe in @($dump.Data.engineProbe.actors)) {
        Test-MortalActorStructuralInvariants -State $State -Group $grp -DumpData $dump.Data -ActorProbe $probe
    }

    foreach ($grownKey in @([string]$gu.grownMorwhaSlotKey, [string]$gu.grownExternalSlotKey)) {
        if ($grownKey.Length -eq 0) { continue }
        $gProbe = Find-ActorProbeBySlotKey -DumpData $dump.Data -SlotKey $grownKey
        Add-Check -State $State -Group $grp -Name "Grown adult '$grownKey' stripped child race/class/voice/TNG exclusions" `
            -Ok ($null -ne $gProbe -and
                 (-not [bool]$gProbe.isChildRace) -and
                 (-not [bool]$gProbe.npcInvariants.hasChildDefaultClass) -and
                 (-not [bool]$gProbe.npcInvariants.hasChildDefaultVoice) -and
                 (-not [bool]$gProbe.npcInvariants.hasTngIgnored) -and
                 (-not [bool]$gProbe.npcInvariants.hasTngExcluded))
    }

    return $dump.Data
}

function Test-Scenario5Persistence {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$DumpsPath,
        [Parameter(Mandatory = $true)]$ExpectTags
    )
    $grp = 'S5_Persistence'
    $preDump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's5_pre_save'
    $postDump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's5_post_load'
    $gcDump = Find-LatestMorwhaDumpByTag -Dir $DumpsPath -Tag 's5_post_gc'

    Add-Check -State $State -Group $grp -Name 'Dumps s5_pre_save, s5_post_load & s5_post_gc present' `
        -Ok ($null -ne $preDump -and $null -ne $postDump -and $null -ne $gcDump)
    if ($null -eq $preDump -or $null -eq $postDump -or $null -eq $gcDump) { return $null }

    $preTs = [string]$preDump.Data.meta.timestampLocal
    $postTs = [string]$postDump.Data.meta.timestampLocal
    $freshPostOk = ($postTs -ge $preTs)
    Add-Check -State $State -Group $grp -Name 's5_post_load dump belongs to current or newer s5_pre_save run' `
        -Ok $freshPostOk `
        -Detail "pre='$preTs', post='$postTs' (unpause Skyrim for 2s after 'mwsanity s5_post' if post dump is still pending)"
    if (-not $freshPostOk) { return $null }

    Test-SetupMatrixAndExpectations -State $State -DumpData $postDump.Data -SourceTag 's5_post_load' -ExpectTags $ExpectTags

    $spawns = $preDump.Data.scenarioContext.spawns
    $gen1Key = [string]$spawns.gen1Donor.slotKey
    $gen2Key = [string]$spawns.gen2Offspring.slotKey
    $kidKey = [string]$spawns.persistedKid.slotKey

    Add-Check -State $State -Group $grp -Name 'Pre-save S5 trio spawned cleanly' `
        -Ok ([bool]$spawns.gen1Donor.ok -and [bool]$spawns.gen2Offspring.ok -and [bool]$spawns.persistedKid.ok)

    $preGen2Spec = Find-RegistrySpecBySlotKey -DumpData $preDump.Data -SlotKey $gen2Key
    Add-Check -State $State -Group $grp -Name 'Pre-save Gen-2 records transitive donorASlotKey -> Gen-1' `
        -Ok ($null -ne $preGen2Spec -and [string]$preGen2Spec.donorASlotKey -eq $gen1Key) `
        -Detail "donorASlotKey='$($preGen2Spec.donorASlotKey)', gen1Key='$gen1Key'"

    foreach ($k in @($gen1Key, $gen2Key, $kidKey)) {
        if ($k.Length -eq 0) { continue }
        $preSpec = Find-RegistrySpecBySlotKey -DumpData $preDump.Data -SlotKey $k
        $preLink = Find-ActiveLinkBySlotKey -DumpData $preDump.Data -SlotKey $k
        $preProbe = Find-ActorProbeBySlotKey -DumpData $preDump.Data -SlotKey $k

        $postSpec = Find-RegistrySpecBySlotKey -DumpData $postDump.Data -SlotKey $k
        $postLink = Find-ActiveLinkBySlotKey -DumpData $postDump.Data -SlotKey $k
        $postProbe = Find-ActorProbeBySlotKey -DumpData $postDump.Data -SlotKey $k

        Add-Check -State $State -Group $grp -Name "${k}: Staged uncommitted pre-save & promoted to committed post-save/load" `
            -Ok ($null -ne $preSpec -and (-not [bool]$preSpec.committed) -and
                 $null -ne $postSpec -and [bool]$postSpec.committed)

        $parityOk = (
            $null -ne $preLink -and $null -ne $postLink -and
            $null -ne $preSpec -and $null -ne $postSpec -and
            $null -ne $preProbe -and $null -ne $postProbe -and
            [string]$preLink.dpfLocalId -eq [string]$postLink.dpfLocalId -and
            [string]$preLink.seed -eq [string]$postLink.seed -and
            [string]$preSpec.hybridSkinId -eq [string]$postSpec.hybridSkinId -and
            [int]$preSpec.chimeraTier -eq [int]$postSpec.chimeraTier -and
            [string]$preProbe.raceEditorId -eq [string]$postProbe.raceEditorId -and
            [string]$preProbe.sex -eq [string]$postProbe.sex -and
            [bool]$preProbe.isChildRace -eq [bool]$postProbe.isChildRace
        )
        Add-Check -State $State -Group $grp -Name "${k}: Pre-save vs. post-load 'MRWH' link, DPF slot, hybrid skin & race parity" `
            -Ok $parityOk

        if ($null -ne $postProbe) {
            Test-MortalActorStructuralInvariants -State $State -Group $grp -DumpData $postDump.Data -ActorProbe $postProbe -Label 'postLoad'
        }
    }

    $postCtx = $postDump.Data.scenarioContext
    Add-Check -State $State -Group $grp -Name 'Zero unsaved staged mortals leaked across Revert/LoadGame' `
        -Ok ((-not [bool]$postCtx.leakedStagedUncommittedLink) -and (-not [bool]$postCtx.leakedStagedUncommittedSpec))

    $gcCtx = $gcDump.Data.scenarioContext
    Add-Check -State $State -Group $grp -Name 'Post-load PurgeUncommittedSpecs & RunGarbageCollection purged ephemeral slot while retaining committed S5 trio' `
        -Ok ([bool]$gcCtx.ephemeralSpawned -and
             [bool]$gcCtx.ephemeralPrePurgeSpecExists -and
             [int]$gcCtx.purgedUncommittedCount -ge 1 -and
             [bool]$gcCtx.ephemeralPurgedCleanly -and
             [bool]$gcCtx.gcReportOk -and
             $null -ne (Find-RegistrySpecBySlotKey -DumpData $gcDump.Data -SlotKey $gen1Key) -and
             $null -ne (Find-RegistrySpecBySlotKey -DumpData $gcDump.Data -SlotKey $gen2Key) -and
             $null -ne (Find-RegistrySpecBySlotKey -DumpData $gcDump.Data -SlotKey $kidKey))

    return $postDump.Data
}

function Test-MorwhaLogHygiene {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$FilePath,
        [bool]$AllowMissingMerChildPackWarning = $false,
        [bool]$AllowMissingBeastChildPackWarning = $false
    )
    $grp = 'LogAudit'
    $exists = Test-Path -LiteralPath $FilePath -PathType Leaf
    Add-Check -State $State -Group $grp -Name 'MORWHA.log exists' -Ok $exists -Detail $FilePath
    if (-not $exists) { return }

    $text = Read-Utf8Strict -FilePath $FilePath
    $lines = @($text -split "`r?`n")
    $errors = New-Object System.Collections.Generic.List[string]
    $unexpectedWarns = New-Object System.Collections.Generic.List[string]

    foreach ($line in $lines) {
        if ($line -match '\[error\]') {
            $errors.Add($line.Trim()) | Out-Null
        } elseif ($line -match '\[warning\]' -or $line -match '\[warn\]') {
            $allowed = $false
            if ($AllowMissingMerChildPackWarning -and
                $line -match 'No Elven/Orc child race pack installed') {
                $allowed = $true
            }
            if ($AllowMissingBeastChildPackWarning -and
                $line -match 'No Khajiit/Argonian child race pack installed') {
                $allowed = $true
            }
            if (-not $allowed) {
                $unexpectedWarns.Add($line.Trim()) | Out-Null
            }
        }
    }

    Add-Check -State $State -Group $grp -Name 'Zero [error] lines in MORWHA.log' `
        -Ok ($errors.Count -eq 0) `
        -Detail $(if ($errors.Count -gt 0) { $errors[0] } else { '0 errors' })
    Add-Check -State $State -Group $grp -Name 'Zero unexpected [warning] lines in MORWHA.log' `
        -Ok ($unexpectedWarns.Count -eq 0) `
        -Detail $(if ($unexpectedWarns.Count -gt 0) { $unexpectedWarns[0] } else { '0 unexpected warnings' })
}

function Invoke-VerifierSuite {
    param(
        [string]$RunScenario,
        [string]$RunExpectSetup,
        [string]$RunDumpsDir,
        [string]$RunLogPath,
        [string]$RunRepoRoot
    )
    $st = New-CheckState
    $expectTags = Parse-ExpectSetupTags -RawExpectSetup $RunExpectSetup
    $observedSetupDump = $null

    if ($RunScenario -in @('all', 'configs')) {
        Test-ShippedMorwhaConfigs -State $st -RootPath $RunRepoRoot
    }
    if ($RunScenario -eq 'env') {
        $envDump = Find-LatestMorwhaDumpByTag -Dir $RunDumpsDir -Tag 'env_setup'
        Add-Check -State $st -Group 'EnvSetup' -Name 'Dump env_setup present' -Ok ($null -ne $envDump)
        if ($null -ne $envDump) {
            $observedSetupDump = $envDump.Data
            Test-SetupMatrixAndExpectations -State $st -DumpData $envDump.Data -SourceTag 'env_setup' -ExpectTags $expectTags
        }
    }
    if ($RunScenario -in @('all', 's1')) {
        $d = Test-Scenario1Adults -State $st -DumpsPath $RunDumpsDir -ExpectTags $expectTags
        if ($null -ne $d) { $observedSetupDump = $d }
    }
    if ($RunScenario -in @('all', 's2')) {
        $d = Test-Scenario2Chimeras -State $st -DumpsPath $RunDumpsDir -ExpectTags $expectTags
        if ($null -ne $d) { $observedSetupDump = $d }
    }
    if ($RunScenario -in @('all', 's3')) {
        $d = Test-Scenario3Children -State $st -DumpsPath $RunDumpsDir -ExpectTags $expectTags
        if ($null -ne $d) { $observedSetupDump = $d }
    }
    if ($RunScenario -in @('all', 's4')) {
        $d = Test-Scenario4Mutations -State $st -DumpsPath $RunDumpsDir -ExpectTags $expectTags
        if ($null -ne $d) { $observedSetupDump = $d }
    }
    if ($RunScenario -in @('all', 's5')) {
        $d = Test-Scenario5Persistence -State $st -DumpsPath $RunDumpsDir -ExpectTags $expectTags
        if ($null -ne $d) { $observedSetupDump = $d }
    }

    if (-not [string]::IsNullOrWhiteSpace($RunLogPath)) {
        $allowMissMer = $false
        $allowMissBeast = $false
        if ($null -ne $observedSetupDump -and $null -ne $observedSetupDump.setupMatrix) {
            $allowMissMer = (-not [bool]$observedSetupDump.setupMatrix.childSetup.hasMerChildPack)
            $allowMissBeast = (-not [bool]$observedSetupDump.setupMatrix.childSetup.hasBeastChildPack)
        }
        Test-MorwhaLogHygiene -State $st -FilePath $RunLogPath `
            -AllowMissingMerChildPackWarning $allowMissMer `
            -AllowMissingBeastChildPackWarning $allowMissBeast
    }

    return $st
}

function Write-SanityMarkdownDigest {
    param(
        [Parameter(Mandatory = $true)]$State,
        [Parameter(Mandatory = $true)][string]$OutPath,
        [string]$RunScenario,
        [string]$RunExpectSetup
    )
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.AppendLine("# M.O.R.W.H.A In-Game Sanity Verification Digest")
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("- **Scenario**: ``$RunScenario``")
    [void]$sb.AppendLine("- **ExpectSetup**: ``$RunExpectSetup``")
    [void]$sb.AppendLine("- **Passed**: ``$($State.Passed)``")
    [void]$sb.AppendLine("- **Failed**: ``$($State.Failed)``")
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("| Status | Group | Check | Detail |")
    [void]$sb.AppendLine("| :--- | :--- | :--- | :--- |")
    foreach ($r in $State.Records) {
        $det = ([string]$r.Detail).Replace('|', '\|')
        [void]$sb.AppendLine("| **$($r.Status)** | ``$($r.Group)`` | $($r.Name) | $det |")
    }
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($OutPath, $sb.ToString(), $utf8NoBom)
}

function Invoke-MorwhaVerifierSelfTest {
    param([Parameter(Mandatory = $true)][string]$ResolvedRoot)

    $selfState = New-CheckState
    $tmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("morwha_sanity_selftest_" + [Guid]::NewGuid().ToString('N'))
    [void][System.IO.Directory]::CreateDirectory($tmpDir)

    try {
        function New-MockActorEntry {
            param(
                [string]$SlotKey,
                [bool]$IsChild = $false,
                [string]$MacroGroup = 'Man',
                [bool]$Committed = $false,
                [int]$ChimeraTier = 0,
                [bool]$HybridSkin = $false,
                [int]$TailKind = 0,
                [bool]$TailBone = $false,
                [int]$FaceVerts = 1211
            )
            $spec = [ordered]@{
                slotKey                 = $SlotKey
                displayName             = $SlotKey
                committed               = $Committed
                donorMode               = 'TwoDonorOffspring'
                topology                = 'HighPolyHead'
                ageBracket              = $(if ($IsChild) { 'Child' } else { 'YoungAdult' })
                sex                     = 'Female'
                seed                    = '0x51A10001CAFE0001'
                racePlugin              = 'Skyrim.esm'
                raceLocalId             = '013746'
                secondaryRacePlugin     = $(if ($ChimeraTier -gt 0 -or $SlotKey -match 'man_mer|capi') { 'Skyrim.esm' } else { '' })
                secondaryRaceLocalId    = $(if ($ChimeraTier -gt 0 -or $SlotKey -match 'man_mer|capi') { '013743' } else { '' })
                chimeraTier             = $ChimeraTier
                hybridSkinId            = $(if ($HybridSkin) { 'coat_tabby_01' } else { '' })
                beastTailKind           = $TailKind
                beastTeethKind          = 0
                donorASlotKey           = $(if ($SlotKey -eq 'sanity_s5_gen2_0002') { 'sanity_s5_gen1_0001' } else { '' })
                donorBSlotKey           = ''
                weight                  = $(if ($IsChild) { 45.0 } else { 50.0 })
                height                  = 1.0
                headPartCount           = 5
                tintLayerCount          = 4
                faceMorphsNonZeroCount  = 12
                faceParts               = @(1, 2139095039, 2, 3)
            }
            $link = [ordered]@{
                slotKey     = $SlotKey
                actorRefId  = 'FF001010'
                dpfLocalId  = '000810'
                donorMode   = 'TwoDonorOffspring'
                seed        = '0x51A10001CAFE0001'
                donorARefId = '00013480'
                donorBRefId = '00013481'
            }
            $probe = [ordered]@{
                slotKey                = $SlotKey
                actorFormId            = 'FF001010'
                actorResolved          = $true
                baseNpcFormId          = '12000810'
                baseNpcResolved        = $true
                baseSourcePlugin       = 'DPF.esp'
                dpfLocalId             = '000810'
                displayName            = $SlotKey
                sex                    = 'Female'
                isChildRace            = $IsChild
                raceFormId             = '00013746'
                raceEditorId           = $(if ($IsChild) { 'NordRaceChild' } else { 'NordRace' })
                raceCanonicalStem      = 'Nord'
                raceMacroGroup         = $MacroGroup
                hasMatchedRegistrySpec = $true
                specCommitted          = $Committed
                npcInvariants          = [ordered]@{
                    faceNpcIsNull                  = $true
                    isRespawnFlagSet               = $false
                    isDeleted                      = $false
                    isDisabled                     = $false
                    weight                         = $(if ($IsChild) { 45.0 } else { 50.0 })
                    height                         = 1.0
                    facePartUnknownIsSentinel      = $true
                    facePartsNonNegativeOrSentinel = $true
                    allTintIndicesValidForRaceSex  = $true
                    maxTintInterpolationValue      = 85
                    voiceMatchesSex                = $true
                    hasChildDefaultClass           = $IsChild
                    hasChildDefaultVoice           = $IsChild
                    hasScarHeadPart                = $false
                    hasSmpHairHeadPart             = $false
                    headPartTopologyConsistent     = $true
                    headPartTopologyNote           = ''
                    faceMeshVertexCount            = $FaceVerts
                    faceTriVertexCount             = $FaceVerts
                    headPartCount                  = 5
                    keywords                       = $(if ($IsChild) { @('TNG_Ignored', 'TNG_Excluded', 'MORWHA_Heritage') } else { @('MORWHA_Heritage') })
                    hasTngIgnored                  = $IsChild
                    hasTngExcluded                 = $IsChild
                    hasForbiddenAdultTngKeyword    = $false
                    hasMorwhaHeritageKeyword       = $true
                }
                skinAndOutfitInvariants = [ordered]@{
                    hasEffectiveSkin               = $true
                    isRuntimeHybridSkin            = $HybridSkin
                    skinHasTngIgnored              = $IsChild
                    skinHasSlot52Addon             = $false
                    skinHasTailAddon               = ($TailKind -gt 0)
                    wornHasSlot52Armor             = $false
                    wornHasTailArmor               = $false
                    childOutfitFamilyMatchesChildUv = $true
                    childOutfitInspectNote         = 'checked'
                }
                scene3dInvariants      = [ordered]@{
                    is3DLoaded                      = $true
                    hasFaceGenNode                  = $true
                    hasPending3dSync                = $false
                    skeletonHasTailBone01           = $TailBone
                    skeletonHasTailBone05           = $TailBone
                    faceDynamicTriVertexCount       = $FaceVerts
                    allGeometriesFiniteBounds       = $true
                    missingVfsDiffuseCount          = 0
                    missingVfsNormalCount           = 0
                    sharedUnclonedTintedShaderCount = 0
                    geometryCount                   = 7
                }
                heritage               = [ordered]@{
                    isMixedHeritage = ($ChimeraTier -gt 0 -or $SlotKey -match 'man_mer|capi')
                    chimeraTier     = $ChimeraTier
                    primaryRace     = 'Nord'
                    secondaryRace   = 'Altmer'
                    groupPair       = $(if ($ChimeraTier -gt 0) { 'ManBeast' } else { 'ManMer' })
                    racePair        = 'NordAltmer'
                    lineageLabel    = 'Nord-Altmer'
                    loreName        = 'Half-Altmer'
                    keywords        = @('MORWHA_Heritage')
                }
            }
            return [pscustomobject]@{ Spec = $spec; Link = $link; Probe = $probe }
        }

        function New-MockSetupMatrix {
            param(
                [string]$Regime = 'rs_children',
                [bool]$HasMer = $true,
                [bool]$HasBeast = $true,
                [bool]$ChildHph = $false
            )
            $uv = if ($Regime -like 'rs_children*') { 'rsc' } else { 'van' }
            $msn = ($uv -eq 'rsc')
            $dyn = if ($Regime -eq 'vanilla_static') { 0 } else { 4 }
            return [ordered]@{
                childSetup   = [ordered]@{
                    initialized                    = $true
                    detectedRegime                 = $Regime
                    childUvFamilyMale              = $uv
                    childUvFamilyFemale            = $uv
                    faceUsesModelSpaceNormalsMale  = $msn
                    faceUsesModelSpaceNormalsFemale = $msn
                    installedChildRaceCount        = (4 + $(if ($HasMer) { 4 } else { 0 }) + $(if ($HasBeast) { 2 } else { 0 }))
                    manChildRaceCount              = 4
                    merChildRaceCount              = $(if ($HasMer) { 4 } else { 0 })
                    beastChildRaceCount            = $(if ($HasBeast) { 2 } else { 0 })
                    dynamicChargenTriRaceCount     = $dyn
                    tailBone01RaceCount            = 4
                    hasMerChildPack                = $HasMer
                    hasBeastChildPack              = $HasBeast
                    childHighPolyHeadIndexed       = $ChildHph
                    playableChildOverhaulDetected  = $false
                    childHybridFurReady            = $true
                    childHybridScaleReady          = $true
                    humanChildNativeMorphSamplesBase = 24
                    humanChildNativeMorphSamplesHph  = 0
                    childRaces                     = @()
                }
                adultSetup   = [ordered]@{
                    dpfAvailable          = $true
                    faceGenFixesLoaded    = $true
                    hdtSmpLoaded          = $true
                    skeeOverrideAvailable = $true
                    highPolyHeadIndexed   = $true
                    tngKeywordsLoaded     = $true
                    bodyUvFamilyMale      = 'himbo'
                    bodyUvFamilyFemale    = 'cbbe'
                }
                chimeraSetup = [ordered]@{
                    configuredTier             = 2
                    configuredTierName         = 'tier2'
                    enableGeneratedHybridSkins = $true
                    generatedSkinResolution    = 'auto'
                    allowSupernaturalEyes      = $false
                    allowScars                 = $false
                    femaleMakeupIntensity      = 1.0
                    discoveredStencilCount     = 90
                    wearableBeastPartsLoaded   = $true
                    adultHybridFurReady        = $true
                    adultHybridScaleReady      = $true
                    tier2HumanoidReady         = $true
                    tier2KhajiitReady          = $true
                    tier2ArgonianReady         = $true
                    tier2KhajiitOnArgonianReady = $true
                    tier2ArgonianOnKhajiitReady = $true
                }
            }
        }

        function Write-MockDumpFile {
            param([string]$Dir, [string]$Tag, $SetupMatrix, [array]$Entries, $ScenarioCtx)
            $obj = [ordered]@{
                meta = [ordered]@{
                    tag                 = $Tag
                    schemaVersion       = 1
                    morwhaVersion       = '1.0.5'
                    timestampLocal      = '20261226_203000_000'
                    coordinatorReady    = $true
                    sessionReady        = $true
                    sessionEpoch        = 2
                    registeredSpecCount = $Entries.Count
                    uncommittedSpecCount = 0
                    activeLinkCount     = $Entries.Count
                }
                setupMatrix = $SetupMatrix
                registrySpecs = @($Entries | ForEach-Object { $_.Spec })
                activeLinks = @($Entries | ForEach-Object { $_.Link })
                engineProbe = [ordered]@{
                    pendingSyncAny                = $false
                    sharedChildRaceSkinsUntouched = $true
                    actors                        = @($Entries | ForEach-Object { $_.Probe })
                }
                scenarioContext = $ScenarioCtx
            }
            $utf8 = New-Object System.Text.UTF8Encoding($false)
            $path = Join-Path $Dir "morwha_dump_${Tag}_20261226_203000_000.json"
            [System.IO.File]::WriteAllText($path, ($obj | ConvertTo-Json -Depth 12), $utf8)
            return $path
        }

        # Case 1: Full RS Children + RS Elven/Beast + HPH + Tier-2 Chimeras positive S1..S5 + clean log + real shipped configs
        $rsDir = Join-Path $tmpDir 'rs_full'
        [void][System.IO.Directory]::CreateDirectory($rsDir)
        $rsSetup = New-MockSetupMatrix -Regime 'rs_children' -HasMer $true -HasBeast $true

        $s1Entries = @(
            (New-MockActorEntry -SlotKey 'sanity_s1_ya'),
            (New-MockActorEntry -SlotKey 'sanity_s1_elder'),
            (New-MockActorEntry -SlotKey 'sanity_s1_rel'),
            (New-MockActorEntry -SlotKey 'sanity_s1_man_mer')
        )
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's1_adults' -SetupMatrix $rsSetup -Entries $s1Entries -ScenarioCtx @{
            spawns = @{
                procYoungAdultF = @{ ok = $true; slotKey = 'sanity_s1_ya' }
                procElderM      = @{ ok = $true; slotKey = 'sanity_s1_elder' }
                relPlayer       = @{ ok = $true; slotKey = 'sanity_s1_rel' }
                offManMer       = @{ ok = $true; slotKey = 'sanity_s1_man_mer' }
            }
        })

        $s2Entries = @(
            (New-MockActorEntry -SlotKey 'sanity_s2_mk' -ChimeraTier 2 -HybridSkin $true -TailKind 1 -TailBone $true),
            (New-MockActorEntry -SlotKey 'sanity_s2_ma' -ChimeraTier 2 -HybridSkin $true -TailKind 2 -TailBone $true),
            (New-MockActorEntry -SlotKey 'sanity_s2_bc' -ChimeraTier 2 -HybridSkin $true -TailKind 1 -TailBone $true),
            (New-MockActorEntry -SlotKey 'sanity_s2_t1' -ChimeraTier 1 -HybridSkin $false)
        )
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's2_chimeras' -SetupMatrix $rsSetup -Entries $s2Entries -ScenarioCtx @{
            spawns = @{
                manKhajiit   = @{ ok = $true; slotKey = 'sanity_s2_mk' }
                merArgonian  = @{ ok = $true; slotKey = 'sanity_s2_ma' }
                beastCross   = @{ ok = $true; slotKey = 'sanity_s2_bc' }
                tier1Control = @{ ok = $true; slotKey = 'sanity_s2_t1' }
            }
        })

        $s3Entries = @(
            (New-MockActorEntry -SlotKey 'sanity_s3_hf' -IsChild $true -FaceVerts 996),
            (New-MockActorEntry -SlotKey 'sanity_s3_hm' -IsChild $true -FaceVerts 996),
            (New-MockActorEntry -SlotKey 'sanity_s3_ck' -IsChild $true -FaceVerts 996 -ChimeraTier 2 -HybridSkin $true -TailKind 1 -TailBone $true),
            (New-MockActorEntry -SlotKey 'sanity_s3_ca' -IsChild $true -FaceVerts 996 -ChimeraTier 2 -HybridSkin $true),
            (New-MockActorEntry -SlotKey 'sanity_s3_mer' -IsChild $true -MacroGroup 'Mer' -FaceVerts 996),
            (New-MockActorEntry -SlotKey 'sanity_s3_orc' -IsChild $true -MacroGroup 'Mer' -FaceVerts 996),
            (New-MockActorEntry -SlotKey 'sanity_s3_khaj' -IsChild $true -MacroGroup 'Beast' -FaceVerts 1100 -TailBone $true),
            (New-MockActorEntry -SlotKey 'sanity_s3_arg' -IsChild $true -MacroGroup 'Beast' -FaceVerts 1100 -TailBone $true)
        )
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's3_children' -SetupMatrix $rsSetup -Entries $s3Entries -ScenarioCtx @{
            coreChildren = @{
                humanGirl          = @{ ok = $true; slotKey = 'sanity_s3_hf' }
                humanBoy           = @{ ok = $true; slotKey = 'sanity_s3_hm' }
                chimeraKhajiitKid  = @{ ok = $true; slotKey = 'sanity_s3_ck' }
                chimeraArgonianKid = @{ ok = $true; slotKey = 'sanity_s3_ca' }
            }
            adaptiveChildAttempts = @{
                merChild      = @{ attempted = $true; expectedSuccess = $true; actualSuccess = $true; slotKey = 'sanity_s3_mer'; leakedSpecOrLink = $false }
                orcChild      = @{ attempted = $true; expectedSuccess = $true; actualSuccess = $true; slotKey = 'sanity_s3_orc'; leakedSpecOrLink = $false }
                khajiitChild  = @{ attempted = $true; expectedSuccess = $true; actualSuccess = $true; slotKey = 'sanity_s3_khaj'; leakedSpecOrLink = $false }
                argonianChild = @{ attempted = $true; expectedSuccess = $true; actualSuccess = $true; slotKey = 'sanity_s3_arg'; leakedSpecOrLink = $false }
            }
        })

        $s4Entries = @(
            (New-MockActorEntry -SlotKey 'sanity_s4_capi'),
            (New-MockActorEntry -SlotKey 'sanity_s4_json'),
            (New-MockActorEntry -SlotKey 'sanity_s4_rr'),
            (New-MockActorEntry -SlotKey 'sanity_s4_kid' -IsChild $true -FaceVerts 996),
            (New-MockActorEntry -SlotKey 'sanity_s4_grown_m'),
            (New-MockActorEntry -SlotKey 'sanity_s4_grown_e')
        )
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's4_mutations' -SetupMatrix $rsSetup -Entries $s4Entries -ScenarioCtx @{
            cApiChecks = @{
                apiVersion = 1; isReady = $true; spawnOk = $true; slotKey = 'sanity_s4_capi'
                updateOk = $true; updatedNameMatches = $true; updatedLevelMatches = $true
                updatedProtectedMatches = $true; heritageOk = $true; heritageIsMixed = $true
            }
            jsonApiChecks = @{ spawnOk = $true; slotKey = 'sanity_s4_json'; updateOk = $true; heritageNonEmpty = $true }
            partialRerollChecks = @{ spawnOk = $true; slotKey = 'sanity_s4_rr'; rerollOk = $true; unmaskedMorphsInvariant = $true; unmaskedBodyRaceSexInvariant = $true }
            growUpChecks = @{
                morwhaKidSourceOk = $true; morwhaKidSlotKey = 'sanity_s4_kid'
                grownMorwhaOk = $true; grownMorwhaSlotKey = 'sanity_s4_grown_m'
                externalChildFound = $true; grownExternalOk = $true; grownExternalSlotKey = 'sanity_s4_grown_e'
            }
        })

        $s5PreEntries = @(
            (New-MockActorEntry -SlotKey 'sanity_s5_gen1_0001' -Committed $false),
            (New-MockActorEntry -SlotKey 'sanity_s5_gen2_0002' -Committed $false -ChimeraTier 2 -HybridSkin $true),
            (New-MockActorEntry -SlotKey 'sanity_s5_kid_0003' -IsChild $true -FaceVerts 996 -Committed $false)
        )
        $s5PostEntries = @(
            (New-MockActorEntry -SlotKey 'sanity_s5_gen1_0001' -Committed $true),
            (New-MockActorEntry -SlotKey 'sanity_s5_gen2_0002' -Committed $true -ChimeraTier 2 -HybridSkin $true),
            (New-MockActorEntry -SlotKey 'sanity_s5_kid_0003' -IsChild $true -FaceVerts 996 -Committed $true)
        )
        $s5PreCtx = @{
            spawns = @{
                gen1Donor    = @{ ok = $true; slotKey = 'sanity_s5_gen1_0001' }
                gen2Offspring = @{ ok = $true; slotKey = 'sanity_s5_gen2_0002' }
                persistedKid = @{ ok = $true; slotKey = 'sanity_s5_kid_0003' }
            }
        }
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's5_pre_save' -SetupMatrix $rsSetup -Entries $s5PreEntries -ScenarioCtx $s5PreCtx)
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's5_post_load' -SetupMatrix $rsSetup -Entries $s5PostEntries -ScenarioCtx @{
            s5ActiveLinkCount = 3; leakedStagedUncommittedLink = $false; leakedStagedUncommittedSpec = $false
        })
        [void](Write-MockDumpFile -Dir $rsDir -Tag 's5_post_gc' -SetupMatrix $rsSetup -Entries $s5PostEntries -ScenarioCtx @{
            ephemeralSpawned = $true; ephemeralPrePurgeSpecExists = $true; purgedUncommittedCount = 1
            ephemeralPurgedCleanly = $true; gcReportOk = $true
        })

        $cleanLog = Join-Path $rsDir 'MORWHA_clean.log'
        [System.IO.File]::WriteAllText($cleanLog, "[20:05:00] [info] MORWHA initialized`n[20:05:01] [info] SynthesisCoordinator: Ready`n")

        $resRs = Invoke-VerifierSuite -RunScenario 'all' -RunExpectSetup 'rs-children,rs-elven-beast,hph-adult,chimera-tier2,tng' `
            -RunDumpsDir $rsDir -RunLogPath $cleanLog -RunRepoRoot $ResolvedRoot
        Add-Check -State $selfState -Group 'SelfTest' -Name 'Positive RS Children + RS Elven/Beast + HPH full S1..S5 + shipped configs passes' `
            -Ok ($resRs.Failed -eq 0 -and $resRs.Passed -gt 60) `
            -Detail "passed=$($resRs.Passed), failed=$($resRs.Failed)"

        # Case 2: Wrong -ExpectSetup profile detection (expecting tk-children on RS Children dump must FAIL)
        $resWrongSetup = Invoke-VerifierSuite -RunScenario 's3' -RunExpectSetup 'tk-children' `
            -RunDumpsDir $rsDir -RunLogPath '' -RunRepoRoot $ResolvedRoot
        Add-Check -State $selfState -Group 'SelfTest' -Name 'Fault detection: -ExpectSetup tk-children rejects RS Children dump' `
            -Ok ($resWrongSetup.Failed -ge 1) -Detail "failed=$($resWrongSetup.Failed)"

        # Case 3: TK/Simple Children without Mer/Beast child packs (fail-closed + expected warning whitelisted)
        $tkDir = Join-Path $tmpDir 'tk_nomerbeast'
        [void][System.IO.Directory]::CreateDirectory($tkDir)
        $tkSetup = New-MockSetupMatrix -Regime 'tk_or_simple_morphable' -HasMer $false -HasBeast $false
        $tkS3Entries = @(
            (New-MockActorEntry -SlotKey 'sanity_s3_hf' -IsChild $true -FaceVerts 1211),
            (New-MockActorEntry -SlotKey 'sanity_s3_hm' -IsChild $true -FaceVerts 1211),
            (New-MockActorEntry -SlotKey 'sanity_s3_ck' -IsChild $true -FaceVerts 1211),
            (New-MockActorEntry -SlotKey 'sanity_s3_ca' -IsChild $true -FaceVerts 1211)
        )
        [void](Write-MockDumpFile -Dir $tkDir -Tag 's3_children' -SetupMatrix $tkSetup -Entries $tkS3Entries -ScenarioCtx @{
            coreChildren = @{
                humanGirl          = @{ ok = $true; slotKey = 'sanity_s3_hf' }
                humanBoy           = @{ ok = $true; slotKey = 'sanity_s3_hm' }
                chimeraKhajiitKid  = @{ ok = $true; slotKey = 'sanity_s3_ck' }
                chimeraArgonianKid = @{ ok = $true; slotKey = 'sanity_s3_ca' }
            }
            adaptiveChildAttempts = @{
                merChild      = @{ attempted = $true; expectedSuccess = $false; actualSuccess = $false; slotKey = ''; leakedSpecOrLink = $false }
                orcChild      = @{ attempted = $true; expectedSuccess = $false; actualSuccess = $false; slotKey = ''; leakedSpecOrLink = $false }
                khajiitChild  = @{ attempted = $true; expectedSuccess = $false; actualSuccess = $false; slotKey = ''; leakedSpecOrLink = $false }
                argonianChild = @{ attempted = $true; expectedSuccess = $false; actualSuccess = $false; slotKey = ''; leakedSpecOrLink = $false }
            }
        })
        $tkLog = Join-Path $tkDir 'MORWHA_tk.log'
        [System.IO.File]::WriteAllText($tkLog, "[20:10:00] [warning] SpawnMortal: MORWHA Kid: No Elven/Orc child race pack installed.`n[20:10:01] [warning] SpawnMortal: MORWHA Kid: No Khajiit/Argonian child race pack installed.`n")

        $resTk = Invoke-VerifierSuite -RunScenario 's3' -RunExpectSetup 'tk-children,no-mer-beast-children' `
            -RunDumpsDir $tkDir -RunLogPath $tkLog -RunRepoRoot $ResolvedRoot
        Add-Check -State $selfState -Group 'SelfTest' -Name 'Positive TK/Simple Children + fail-closed missing Mer/Beast packs passes' `
            -Ok ($resTk.Failed -eq 0) -Detail "passed=$($resTk.Passed), failed=$($resTk.Failed)"

        # Case 4: Tampered child safety (Slot 52 addon + tail without TailBone01 + outfit neck-seam mismatch) must FAIL
        $badKidDir = Join-Path $tmpDir 'tampered_kid'
        [void][System.IO.Directory]::CreateDirectory($badKidDir)
        $badKid = New-MockActorEntry -SlotKey 'sanity_s3_hf' -IsChild $true -FaceVerts 1211 -TailKind 1 -TailBone $false
        $badKid.Probe.skinAndOutfitInvariants.skinHasSlot52Addon = $true
        $badKid.Probe.skinAndOutfitInvariants.childOutfitFamilyMatchesChildUv = $false
        [void](Write-MockDumpFile -Dir $badKidDir -Tag 's3_children' -SetupMatrix $tkSetup -Entries @($badKid) -ScenarioCtx @{
            coreChildren = @{
                humanGirl = @{ ok = $true; slotKey = 'sanity_s3_hf' }
                humanBoy = @{ ok = $false; slotKey = '' }
                chimeraKhajiitKid = @{ ok = $false; slotKey = '' }
                chimeraArgonianKid = @{ ok = $false; slotKey = '' }
            }
            adaptiveChildAttempts = @{}
        })
        $resBadKid = Invoke-VerifierSuite -RunScenario 's3' -RunExpectSetup 'auto' `
            -RunDumpsDir $badKidDir -RunLogPath '' -RunRepoRoot $ResolvedRoot
        Add-Check -State $selfState -Group 'SelfTest' -Name 'Fault detection: Slot 52 / missing TailBone01 / neck-seam mismatch rejected' `
            -Ok ($resBadKid.Failed -ge 3) -Detail "failed=$($resBadKid.Failed)"

        # Case 5: Log [error] and unexpected [warning] fault detection
        $errLog = Join-Path $tmpDir 'MORWHA_err.log'
        [System.IO.File]::WriteAllText($errLog, "[20:11:00] [warning] Unexpected shader leak`n[20:11:01] [error] HydrateTesNpc failed`n")
        $resErrLog = Invoke-VerifierSuite -RunScenario 'configs' -RunExpectSetup 'auto' `
            -RunDumpsDir $rsDir -RunLogPath $errLog -RunRepoRoot $ResolvedRoot
        Add-Check -State $selfState -Group 'SelfTest' -Name 'Fault detection: MORWHA.log [error] & unexpected [warning] rejected' `
            -Ok ($resErrLog.Failed -eq 2) -Detail "failed=$($resErrLog.Failed)"
    } finally {
        if (Test-Path -LiteralPath $tmpDir) {
            Remove-Item -LiteralPath $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }

    return $selfState
}

$resolvedRoot = Resolve-RepoRootPath -ExplicitRoot $RepoRoot
if ([string]::IsNullOrWhiteSpace($DumpsDir)) {
    $DumpsDir = Join-Path $resolvedRoot 'SKSE\Plugins\MORWHA\dumps'
}

if ($SelfTest) {
    $state = Invoke-MorwhaVerifierSelfTest -ResolvedRoot $resolvedRoot
} else {
    $state = Invoke-VerifierSuite `
        -RunScenario $Scenario `
        -RunExpectSetup $ExpectSetup `
        -RunDumpsDir $DumpsDir `
        -RunLogPath $LogPath `
        -RunRepoRoot $resolvedRoot
}

if (-not [string]::IsNullOrWhiteSpace($ReportPath)) {
    Write-SanityMarkdownDigest -State $state -OutPath $ReportPath -RunScenario $Scenario -RunExpectSetup $ExpectSetup
}

foreach ($rec in $state.Records) {
    if ($rec.Status -eq 'FAIL') {
        Write-Host "[FAIL] [$($rec.Group)] $($rec.Name)$(if ($rec.Detail) { ' :: ' + $rec.Detail })" -ForegroundColor Red
    } elseif ($SelfTest) {
        Write-Host "[PASS] [$($rec.Group)] $($rec.Name)$(if ($rec.Detail) { ' :: ' + $rec.Detail })" -ForegroundColor Green
    }
}

Write-Host ""
Write-Host "MORWHA Sanity Summary: Passed=$($state.Passed), Failed=$($state.Failed)" -ForegroundColor $(if ($state.Failed -eq 0) { 'Green' } else { 'Red' })
if ($state.Failed -gt 0) {
    exit 1
}
exit 0

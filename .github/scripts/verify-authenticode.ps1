param(
    [Parameter(Mandatory = $true)]
    [string[]]$Path,
    [Parameter(Mandatory = $true)]
    [Security.Cryptography.X509Certificates.X509Certificate2]$ExpectedCertificate,
    [string]$ExpectedPublisher,
    [switch]$TestSigning
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class KytyPlusWinTrust
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct WINTRUST_FILE_INFO
    {
        public UInt32 cbStruct;
        [MarshalAs(UnmanagedType.LPWStr)] public string pcwszFilePath;
        public IntPtr hFile;
        public IntPtr pgKnownSubject;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct WINTRUST_DATA
    {
        public UInt32 cbStruct;
        public IntPtr pPolicyCallbackData;
        public IntPtr pSIPClientData;
        public UInt32 dwUIChoice;
        public UInt32 fdwRevocationChecks;
        public UInt32 dwUnionChoice;
        public IntPtr pFile;
        public UInt32 dwStateAction;
        public IntPtr hWVTStateData;
        public IntPtr pwszURLReference;
        public UInt32 dwProvFlags;
        public UInt32 dwUIContext;
        public IntPtr pSignatureSettings;
    }

    [DllImport("wintrust.dll", ExactSpelling = true, PreserveSig = true, CharSet = CharSet.Unicode)]
    private static extern Int32 WinVerifyTrust(
        IntPtr hwnd,
        ref Guid pgActionID,
        ref WINTRUST_DATA pWVTData
    );

    public static Int32 VerifyFile(string path)
    {
        var fileInfo = new WINTRUST_FILE_INFO();
        fileInfo.cbStruct = (UInt32)Marshal.SizeOf(typeof(WINTRUST_FILE_INFO));
        fileInfo.pcwszFilePath = path;
        fileInfo.hFile = IntPtr.Zero;
        fileInfo.pgKnownSubject = IntPtr.Zero;

        IntPtr fileInfoPtr = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(WINTRUST_FILE_INFO)));
        Marshal.StructureToPtr(fileInfo, fileInfoPtr, false);
        try
        {
            var data = new WINTRUST_DATA();
            data.cbStruct = (UInt32)Marshal.SizeOf(typeof(WINTRUST_DATA));
            data.dwUIChoice = 2;                // WTD_UI_NONE
            data.fdwRevocationChecks = 0;       // WTD_REVOKE_NONE
            data.dwUnionChoice = 1;             // WTD_CHOICE_FILE
            data.pFile = fileInfoPtr;
            data.dwStateAction = 1;             // WTD_STATEACTION_VERIFY
            // Avoid online CRL/OCSP lookups in CI. The signature and certificate
            // trust chain are still checked; revocation status is not checked here.
            data.dwProvFlags = 0x0010 | 0x1000;  // WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL

            Guid action = new Guid("00AAC56B-CD44-11d0-8CC2-00C04FC295EE");
            Int32 status;
            try
            {
                status = WinVerifyTrust(IntPtr.Zero, ref action, ref data);
            }
            finally
            {
                data.dwStateAction = 2;         // WTD_STATEACTION_CLOSE
                WinVerifyTrust(IntPtr.Zero, ref action, ref data);
            }
            return status;
        }
        finally
        {
            Marshal.DestroyStructure(fileInfoPtr, typeof(WINTRUST_FILE_INFO));
            Marshal.FreeHGlobal(fileInfoPtr);
        }
    }
}
'@

# Read the embedded signer directly. CreateFromSignedFile may wait on network
# certificate discovery before WinVerifyTrust gets its cache-only flags.
function Get-EmbeddedSigner([string]$File) {
    $stream = [IO.File]::OpenRead($File)
    try {
        $pe = [Reflection.PortableExecutable.PEReader]::new($stream)
        $directory = $pe.PEHeaders.PEHeader.CertificateTableDirectory
        if ($directory.Size -lt 8 -or $directory.RelativeVirtualAddress -le 0 -or
            ([long]$directory.RelativeVirtualAddress + $directory.Size) -gt $stream.Length) {
            throw "Missing Authenticode certificate table in $File"
        }
        # For the security directory the PE address is a file offset.
        $stream.Position = $directory.RelativeVirtualAddress
        $reader = [IO.BinaryReader]::new($stream)
        $length = $reader.ReadUInt32()
        $revision = $reader.ReadUInt16()
        $type = $reader.ReadUInt16()
        if ($length -le 8 -or $length -gt $directory.Size -or $revision -ne 0x200 -or $type -ne 2) {
            throw "Invalid WIN_CERTIFICATE in $File"
        }
        $cms = [Security.Cryptography.Pkcs.SignedCms]::new()
        $cms.Decode($reader.ReadBytes([int]$length - 8))
        if ($cms.SignerInfos.Count -ne 1) { throw "Expected one Authenticode signer in $File" }
        return $cms.SignerInfos[0].Certificate
    } finally {
        if ($pe) { $pe.Dispose() }
        $stream.Dispose()
    }
}

$store = $null
$added = $false
try {
    if ($TestSigning) {
        # Only the certificate fetched independently from the selected test policy
        # is eligible for temporary trust on this disposable Windows runner.
        $store = [Security.Cryptography.X509Certificates.X509Store]::new('Root', 'CurrentUser')
        $store.Open('ReadWrite')
        if (!$store.Certificates.Contains($ExpectedCertificate)) {
            $store.Add($ExpectedCertificate)
            $added = $true
        }
    }
    foreach ($file in $Path) {
        $signer = Get-EmbeddedSigner $file
        if (!$signer -or $signer.GetCertHashString([Security.Cryptography.HashAlgorithmName]::SHA256) -ne $ExpectedCertificate.GetCertHashString([Security.Cryptography.HashAlgorithmName]::SHA256)) {
            throw "Unexpected Authenticode signer in $file"
        }
        if ($ExpectedPublisher) {
            $publisher = $signer.GetNameInfo([Security.Cryptography.X509Certificates.X509NameType]::SimpleName, $false)
            if ($publisher -cne $ExpectedPublisher) {
                throw "Unexpected Authenticode publisher in $file. Expected Subject CN '$ExpectedPublisher'; got '$publisher' (Subject: $($signer.Subject))"
            }
            Write-Host "Verified Authenticode Subject CN '$publisher' for $file"
        }
        $status = [KytyPlusWinTrust]::VerifyFile($file)
        if ($status -ne 0) { throw "WinVerifyTrust rejected ${file}: $status" }
        Write-Host "Verified $file with certificate subject $($signer.Subject)"
    }
} finally {
    if ($added) { $store.Remove($ExpectedCertificate) }
    if ($store) { $store.Close() }
}

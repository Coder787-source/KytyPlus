param(
    [Parameter(Mandatory = $true)]
    [string[]]$Path,

    [switch]$TrustEmbeddedSigner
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

foreach ($file in $Path) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Executable to verify does not exist: $file"
    }

    Write-Host "Reading embedded Authenticode signer from $file"
    $signer = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new(
        [System.Security.Cryptography.X509Certificates.X509Certificate]::CreateFromSignedFile($file)
    )
    if (!$signer.Thumbprint) {
        throw "$file has no embedded Authenticode signer certificate"
    }

    $addedToRoot = $false
    if ($TrustEmbeddedSigner) {
        # The SignPath test policy uses a development certificate. Trust only that
        # exact certificate in this disposable runner, never on end-user machines.
        $rootStore = [System.Security.Cryptography.X509Certificates.X509Store]::new(
            [System.Security.Cryptography.X509Certificates.StoreName]::Root,
            [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser
        )
        try {
            $rootStore.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
            $existing = $rootStore.Certificates.Find(
                [System.Security.Cryptography.X509Certificates.X509FindType]::FindByThumbprint,
                $signer.Thumbprint,
                $false
            )
            if ($existing.Count -eq 0) {
                $rootStore.Add($signer)
                $addedToRoot = $true
            }
        }
        finally {
            $rootStore.Close()
        }
    }

    try {
        Write-Host "Verifying Authenticode signature for $file with WinVerifyTrust (revocation lookups disabled)"
        $status = [KytyPlusWinTrust]::VerifyFile($file)
        if ($status -ne 0) {
            throw "$file Authenticode verification failed: WinVerifyTrust status=$status"
        }
        Write-Host "Authenticode signature verified; signer=$($signer.Subject); thumbprint=$($signer.Thumbprint)"
    }
    finally {
        if ($addedToRoot) {
            $cleanupStore = [System.Security.Cryptography.X509Certificates.X509Store]::new(
                [System.Security.Cryptography.X509Certificates.StoreName]::Root,
                [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser
            )
            try {
                $cleanupStore.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
                $cleanupStore.Remove($signer)
            }
            finally {
                $cleanupStore.Close()
            }
        }
    }
}

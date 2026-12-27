package apklayer.host;

import android.content.pm.Signature;
import android.content.pm.SigningDetails;
import android.content.pm.SigningInfo;
import org.robolectric.annotation.Implementation;
import org.robolectric.annotation.Implements;
import org.robolectric.annotation.RealObject;
import org.robolectric.shadows.ShadowSigningInfo;

/** Robolectric's ShadowSigningInfo returns its own unset `signatures` field for every real SigningInfo, so apps reading
 * PackageInfo.signingInfo.getApkContentsSigners() (Droid-ify's ReleaseFileValidator, signature checks) saw null and rejected
 * valid APKs as "Invalid signature". Delegate to the real SigningDetails when one is present. */
@Implements(value = SigningInfo.class, isInAndroidSdk = false)
public class ShadowHostSigningInfo extends ShadowSigningInfo {
    @RealObject private SigningInfo real;

    private SigningDetails details() {
        SigningDetails d = real == null ? null : real.getSigningDetails();
        return d == SigningDetails.UNKNOWN ? null : d;
    }

    @Implementation
    protected boolean hasMultipleSigners() {
        SigningDetails d = details();
        return d == null ? super.hasMultipleSigners() : d.getSignatures() != null && d.getSignatures().length > 1;
    }

    @Implementation
    protected boolean hasPastSigningCertificates() {
        SigningDetails d = details();
        return d == null ? super.hasPastSigningCertificates() : d.hasPastSigningCertificates();
    }

    @Implementation
    protected Signature[] getSigningCertificateHistory() {
        SigningDetails d = details();
        if (d == null) return super.getSigningCertificateHistory();
        if (d.getSignatures() != null && d.getSignatures().length > 1) return null;
        return d.hasPastSigningCertificates() ? d.getPastSigningCertificates() : d.getSignatures();
    }

    @Implementation
    protected Signature[] getApkContentsSigners() {
        SigningDetails d = details();
        return d == null ? super.getApkContentsSigners() : d.getSignatures();
    }
}

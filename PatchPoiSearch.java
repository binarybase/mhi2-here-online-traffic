/*
 * PatchPoiSearch — surgical bytecode patch that restores the MMI's online POI
 * search ("Google search" / online destinations), typed and spoken, on Audi
 * MHI2 after Audi Connect's backend went away.
 *
 * Target bundle : eso/bundles/service.dsi.poi_1.0.0.20181126-1131.jar
 *
 *  why    : every search goes through
 *               connectionFactory.http_method(<GET|POST>, <service>, urlParams, ...)
 *           which resolves <service> via Audi's serviceList at
 *           ER-mib2high-mbbservices.audi-connect.de. That host now resets the
 *           TLS handshake, so every search dies before a request is sent:
 *             downloadPOI: Exception: run: Could not get the serviceList:
 *             Reason ErrorCode = 6: ERRORCODE_CONNECTIVITY_ERROR  (returnCode 56)
 *  where  : de.eso.mib.online.poi.listener.PoiDownloadImpl.downloadPOI
 *             GET  "poi_v2" (free text) and "fpi_v2" / "parkinfo_v1" /
 *             "gasstations_v1" / "poi-echarge" (categories)       2 call sites
 *           de.eso.mib.online.poi.listener.PoiVoiceDownloadImpl.downloadPOI
 *             POST "poivoice_v1": the voice_encoder_app's Speex upload
 *             (speex_byte, 16 kHz), streamed by the VoiceResponseWriter  1 site
 *  how    : each call is wrapped so that, when the flag file exists, it becomes
 *               connectionFactory.http_method(<method>, <backend>/<service>?<urlParams>,
 *                                             <same writer/props/monitor>)
 *           The URL overload goes straight to the HTTP transport ("use no
 *           auth": no serviceList, no OAuth); for GET it is what http_get
 *           calls. Our on-device backend answers with the same
 *           POIOnlineSearchResult XML the stock XmlManagerNanoParser reads
 *           (HERE Geocoding & Search; voice transcribed by Google
 *           Speech-to-Text). Flag absent => the original call runs unchanged
 *           (stock behaviour), so toggling needs no restart.
 *
 * Two static helpers (__poiBackendUrl / __pctEncode) are added to
 * PoiDownloadImpl (package-private, shared with PoiVoiceDownloadImpl); every
 * other byte of the jar is copied verbatim.
 *
 * Usage:
 *   java -cp javassist.jar:. PatchPoiSearch <in.jar> <out.jar> <deps> \
 *        [backendUrl=http://10.173.189.1:8099/poi/] [flagFile=/mnt/persist/poi_backend_here]
 *   deps = classpath with service.core.registration, service.http and
 *          service.lib.util (types of the patched call sites).
 */
import javassist.CannotCompileException;
import javassist.ClassPool;
import javassist.CtClass;
import javassist.CtMethod;
import javassist.CtNewMethod;
import javassist.expr.ExprEditor;
import javassist.expr.MethodCall;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.HashMap;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

public class PatchPoiSearch {

    private static final String DOWNLOAD_CLASS =
            "de.eso.mib.online.poi.listener.PoiDownloadImpl";
    private static final String VOICE_CLASS =
            "de.eso.mib.online.poi.listener.PoiVoiceDownloadImpl";
    private static final String DOWNLOAD_METHOD = "downloadPOI";
    // Text search (TypeOfRequest 1) + dynamic categories (TypeOfRequest 2).
    private static final int TEXT_CALL_SITES = 2;
    private static final int VOICE_CALL_SITES = 1;

    private static final String FACTORY_IFACE =
            "de.eso.mib.online.core.registration.interfaces.OnlineConnectionFactory";
    // http_method(String method, String service, Map urlParams, ResponseWriter,
    //             Properties reqprop, IHttpCallbackEvent isActive)
    private static final String HTTP_METHOD_SIG =
            "(Ljava/lang/String;Ljava/lang/String;Ljava/util/Map;"
          + "Lde/audi/connection/util/ResponseWriter;Ljava/util/Properties;"
          + "Lde/eso/mib/online/utils/interfaces/IHttpCallbackEvent;)"
          + "Lde/eso/mib/online/utils/misc/CancelableInputStreamReader;";

    private static final String DEFAULT_BACKEND = "http://10.173.189.1:8099/poi/";
    // Presence of this file selects our backend per search; absence = stock.
    private static final String DEFAULT_FLAG_FILE = "/mnt/persist/poi_backend_here";

    public static void main(String[] args) throws Exception {
        if (args.length < 3) {
            System.err.println("Usage: PatchPoiSearch <in.jar> <out.jar> <deps-classpath> "
                    + "[backendUrl=" + DEFAULT_BACKEND + "] [flagFile=" + DEFAULT_FLAG_FILE + "]");
            System.exit(2);
        }
        String inJar = args[0];
        String outJar = args[1];
        String deps = args[2];
        String backend = (args.length > 3 && args[3].length() > 0) ? args[3] : DEFAULT_BACKEND;
        String flagFile = (args.length > 4 && args[4].length() > 0) ? args[4] : DEFAULT_FLAG_FILE;
        if (!backend.endsWith("/")) backend = backend + "/";
        for (String s : new String[] { backend, flagFile }) {
            if (s.indexOf('"') >= 0 || s.indexOf('\\') >= 0) {
                System.err.println("argument contains illegal characters: " + s);
                System.exit(2);
            }
        }

        ClassPool cp = new ClassPool(true);
        cp.insertClassPath(inJar);
        for (String p : deps.split(java.io.File.pathSeparator)) {
            if (p.length() > 0) cp.insertClassPath(p);
        }

        // Map of "internal/name.class" -> patched bytecode.
        Map<String, byte[]> patched = new HashMap<String, byte[]>();

        CtClass text = cp.get(DOWNLOAD_CLASS);
        if (text.isFrozen()) text.defrost();

        // RFC 3986 percent-encoding of UTF-8 bytes. Hand-rolled instead of
        // java.net.URLEncoder so it only needs String.getBytes(String) from the
        // CDC 1.1 class library.
        text.addMethod(CtNewMethod.make(
                "static void __pctEncode(StringBuffer sb, String s)"
              + "    throws java.io.UnsupportedEncodingException {"
              + "  byte[] b = s.getBytes(\"UTF-8\");"
              + "  String hex = \"0123456789ABCDEF\";"
              + "  for (int i = 0; i < b.length; i++) {"
              + "    int c = b[i] & 0xff;"
              + "    if ((c >= 97 && c <= 122) || (c >= 65 && c <= 90) || (c >= 48 && c <= 57)"
              + "        || c == 45 || c == 46 || c == 95 || c == 126) {"
              + "      sb.append((char) c);"
              + "    } else {"
              + "      sb.append('%'); sb.append(hex.charAt(c >> 4)); sb.append(hex.charAt(c & 15));"
              + "    }"
              + "  } }", text));

        // <backend><service>?k=v&... from the bundle's own urlParams map.
        text.addMethod(CtNewMethod.make(
                "static java.net.URL __poiBackendUrl(String service, java.util.Map params)"
              + "    throws java.io.IOException {"
              + "  StringBuffer sb = new StringBuffer(\"" + backend + "\");"
              + "  __pctEncode(sb, service);"
              + "  char sep = '?';"
              + "  java.util.Iterator it = params.keySet().iterator();"
              + "  while (it.hasNext()) {"
              + "    Object k = it.next();"
              + "    Object v = params.get(k);"
              + "    if (k == null || v == null) continue;"
              + "    sb.append(sep); sep = '&';"
              + "    __pctEncode(sb, k.toString());"
              + "    sb.append('=');"
              + "    __pctEncode(sb, v.toString());"
              + "  }"
              + "  return new java.net.URL(sb.toString()); }", text));

        String wrapped =
                "{ if (new java.io.File(\"" + flagFile + "\").exists()) {"
              + "    $_ = $0.http_method($1, " + DOWNLOAD_CLASS + ".__poiBackendUrl($2, $3), $4, $5, $6);"
              + "  } else {"
              + "    $_ = $proceed($$);"
              + "  } }";

        redirect(text, wrapped, TEXT_CALL_SITES);
        patched.put(DOWNLOAD_CLASS.replace('.', '/') + ".class", text.toBytecode());

        CtClass voice = cp.get(VOICE_CLASS);
        if (voice.isFrozen()) voice.defrost();
        redirect(voice, wrapped, VOICE_CALL_SITES);
        patched.put(VOICE_CLASS.replace('.', '/') + ".class", voice.toBytecode());

        System.out.println("OK: text/category + voice search redirected (flag=" + flagFile
                + " -> " + backend + "<service>?...)");

        // ── Copy jar verbatim, swapping only the patched class entries ─────────
        // (preserves entry order so META-INF/MANIFEST.MF stays first for OSGi).
        int copied = 0;
        int replaced = 0;
        byte[] buf = new byte[8192];
        try (ZipInputStream zin = new ZipInputStream(new BufferedInputStream(new FileInputStream(inJar)));
             ZipOutputStream zout = new ZipOutputStream(new BufferedOutputStream(new FileOutputStream(outJar)))) {
            ZipEntry e;
            while ((e = zin.getNextEntry()) != null) {
                zout.putNextEntry(new ZipEntry(e.getName()));
                byte[] repl = patched.get(e.getName());
                if (repl != null) {
                    zout.write(repl);
                    replaced++;
                } else {
                    int n;
                    while ((n = zin.read(buf)) > 0) {
                        zout.write(buf, 0, n);
                    }
                }
                zout.closeEntry();
                zin.closeEntry();
                copied++;
            }
        }
        if (replaced != patched.size()) {
            System.err.println("ERROR: expected to replace " + patched.size()
                    + " class entries but replaced " + replaced);
            System.exit(1);
        }
        System.out.println("DONE: entries copied = " + copied + ", classes replaced = " + replaced);
        System.out.println("      output = " + outJar);
    }

    // Wrap every service-name http_method call in cc.downloadPOI; abort unless
    // exactly `expected` call sites were found (guards against another bundle
    // version silently getting a partial patch).
    private static void redirect(CtClass cc, final String wrapped, int expected) throws Exception {
        final int[] sites = new int[1];
        CtMethod m = cc.getDeclaredMethod(DOWNLOAD_METHOD);
        m.instrument(new ExprEditor() {
            public void edit(MethodCall mc) throws CannotCompileException {
                if (FACTORY_IFACE.equals(mc.getClassName())
                        && "http_method".equals(mc.getMethodName())
                        && HTTP_METHOD_SIG.equals(mc.getSignature())) {
                    mc.replace(wrapped);
                    sites[0]++;
                }
            }
        });
        if (sites[0] != expected) {
            System.err.println("ERROR: expected " + expected + " http_method call sites in "
                    + cc.getName() + "." + DOWNLOAD_METHOD + ", found " + sites[0]
                    + " (different bundle version?)");
            System.exit(1);
        }
        System.out.println("OK: " + cc.getSimpleName() + "." + DOWNLOAD_METHOD + " patched at "
                + sites[0] + " call site(s)");
    }
}

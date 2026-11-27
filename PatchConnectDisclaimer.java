/*
 * PatchConnectDisclaimer — removes the "use Audi connect only when the traffic
 * situation permits" screen the HMI shows when Audi connect is opened while
 * driving.
 *
 * Target : the HMI itself (lsd.jxe, not an OSGi bundle):
 *            de.audi.tghu.online.app.remotehmi.RemoteHMIService
 *          taken from a jxe2jar conversion of the car's own /ifs/lsd.jxe
 *          (MU0910, jxe_tools/work/lsd_new.jar).
 *  why   : the online state machine (OnlineSMM, transitions 230123 / 230134 /
 *          230346 into the remote-HMI apps) enters directly when
 *            ChoiceModel 151 == 0          (car standing)
 *          or ButtonModel 230562 status > 1 (disclaimer already confirmed),
 *          and otherwise shows screen 230083 (remoteHmiDisclaimer, text 230082,
 *          OK = model 230562). RemoteHMIService's constructor sets that button
 *          to status 1; pressing OK (processDisclaimerResult(true)) sets 2.
 *  how   : append to every constructor
 *              if (new java.io.File(<flag>).exists()) this.disclaimerButton.setStatus(2);
 *          i.e. the disclaimer counts as confirmed from start-up. Flag absent
 *          => stock (status stays 1). Nothing else in the class changes.
 *
 * The patched class goes into its own jar that is put first on the HMI's
 * -Xbootclasspath in lsd.sh (like the car's existing nav_kombi_patch.jar /
 * carplay_hook.jar), so it shadows the ROM class in lsd.jxe.
 *
 * Usage (run with the Zulu 8 JDK, like the car's other HMI patches):
 *   java -cp javassist.jar:. PatchConnectDisclaimer <lsd.jar> <classesDir> [flagFile]
 *       writes <classesDir>/de/audi/.../RemoteHMIService.class; build_disclaimer.sh
 *       packages it with Zulu's `jar cf` (same jar layout as nav_kombi_patch.jar).
 *   java -cp javassist.jar:. PatchConnectDisclaimer --harness <outDir>
 *       writes HmiJ9Check.class (class version 46): Class.forName() of every
 *       argument, for a load/verify run in a separate J9 on the car.
 */
import javassist.ClassPool;
import javassist.CtClass;
import javassist.CtConstructor;
import javassist.CtNewMethod;


public class PatchConnectDisclaimer {
    static final String TARGET = "de.audi.tghu.online.app.remotehmi.RemoteHMIService";

    public static void main(String[] a) throws Exception {
        if (a.length == 2 && a[0].equals("--harness")) {
            harness(a[1]);
            return;
        }
        if (a.length < 2) {
            System.err.println("usage: PatchConnectDisclaimer <lsd.jar> <classesDir> [flagFile]");
            System.exit(2);
        }
        String flag = a.length > 2 ? a[2] : "/mnt/persist/no_connect_disclaimer";

        ClassPool pool = new ClassPool(true);
        pool.insertClassPath(a[0]);
        CtClass c = pool.get(TARGET);
        int major = c.getClassFile().getMajorVersion();
        CtConstructor[] ctors = c.getDeclaredConstructors();
        if (ctors.length == 0) throw new IllegalStateException("no constructor in " + TARGET);
        for (int i = 0; i < ctors.length; i++) {
            ctors[i].insertAfter(
                "if (new java.io.File(\"" + flag + "\").exists()) { this.disclaimerButton.setStatus(2); }");
            System.out.println("  patched " + ctors[i].getLongName());
        }
        if (c.getClassFile().getMajorVersion() != major)
            throw new IllegalStateException("class version changed: " + major + " -> " + c.getClassFile().getMajorVersion());

        c.writeFile(a[1]);
        System.out.println("wrote " + a[1] + "/" + TARGET.replace('.', '/') + ".class (class version "
            + major + ", flag " + flag + ")");
    }

    /* J9 / CDC 1.1 safe main: javassist compiles '+' to StringBuffer. */
    static void harness(String dir) throws Exception {
        ClassPool cp = new ClassPool(true);
        CtClass h = cp.makeClass("HmiJ9Check");
        h.getClassFile().setMajorVersion(46);
        h.getClassFile().setMinorVersion(0);
        h.addMethod(CtNewMethod.make(
            "public static void main(String[] args) {"
          + "  for (int i = 0; i < args.length; i++) {"
          + "    try {"
          + "      Class.forName(args[i]);"
          + "      System.out.println(\"OK verified+initialized \" + args[i]);"
          + "    } catch (ExceptionInInitializerError e) {"
          + "      System.out.println(\"OK verified (static init needs the HMI: \" + e.getException() + \") \" + args[i]);"
          + "    } catch (Throwable t) {"
          + "      System.out.println(\"FAIL \" + args[i] + \": \" + t);"
          + "    }"
          + "  }"
          + "}", h));
        h.writeFile(dir);
        System.out.println("wrote " + dir + "/HmiJ9Check.class");
    }
}

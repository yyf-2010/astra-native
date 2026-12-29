package astra.test;

import io.netty.buffer.Unpooled;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.HexFormat;
import java.util.Optional;

// Optional local compatibility test, pinned to the 1.21.11 server jar.
// Use its public ServerboundCustomClickActionPacket stream codec in isolation.
// Only synthetic C++ unit-test vectors enter this process. No network or game.
public class DialogCodec {
    public static void main(String[] args) throws Exception {
        var packet = Class.forName("abx");
        var codec = packet.getField("a").get(null);
        var decode = Class.forName("aap").getMethod("decode", Object.class);
        var payload = packet.getMethod("e");
        var id = packet.getMethod("b");
        var compound = Class.forName("uz");
        var fixture = compound.getConstructor().newInstance();
        compound.getMethod("a", String.class, byte.class).invoke(fixture, "source", (byte) 42);
        compound.getMethod("a", String.class, float.class).invoke(fixture, "light", -0.25f);
        int i = 0;
        var input = new BufferedReader(new InputStreamReader(System.in));
        for (String line; (line = input.readLine()) != null; ++i) {
            var buf = Unpooled.wrappedBuffer(HexFormat.of().parseHex(line));
            try {
                var value = decode.invoke(codec, buf);
                var tag = (Optional<?>) payload.invoke(value);
                var name = i < 2 || i == 3 ? "lab:slider" : "a:b";
                if (buf.isReadable() || !id.invoke(value).toString().equals(name)
                    || tag.isEmpty() != (i == 2) || (i < 2 && !tag.equals(Optional.of(fixture)))) {
                    throw new AssertionError("Bad Java decode of vector " + i);
                }
            } finally {
                buf.release();
            }
        }
        if (i != 6) throw new AssertionError("Expected 6 vectors, got " + i);
        System.out.println("Java 1.21.11 decoded all 6 custom action vectors with no trailing bytes.");
    }
}

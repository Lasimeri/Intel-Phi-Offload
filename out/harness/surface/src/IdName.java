import net.minecraft.world.level.block.Block;
public class IdName {
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        for (String s : a) Boot.out(s + " = " + Block.BLOCK_STATE_REGISTRY.byId(Integer.parseInt(s)));
        System.exit(0);
    }
}

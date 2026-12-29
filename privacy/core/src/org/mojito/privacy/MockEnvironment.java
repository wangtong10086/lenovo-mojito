// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.*;

/** One synthetic scene for an installation boundary. Never accepts live resource samples. */
public record MockEnvironment(String revision, double latitude, double longitude,
        double altitudeMeters, float accuracyMeters) {
    private static final Set<Resource> SCENE_RESOURCES=Set.of(Resource.LOCATION,
            Resource.WIFI_INFO,Resource.BLUETOOTH_INFO,Resource.SENSORS,Resource.DEVICE_INFO,Resource.SCREEN_CAPTURE);
    private static final Set<String> FIELDS=Set.of("seed","latitude","longitude","altitudeMeters","accuracyMeters");

    /** Read and observe, and future associated environment adapters, consume the same scene.
     * Conflicting fragments require a single batch edit; an operation never silently wins.
     */
    public static MockEnvironment from(Policy policy, byte[] installation) {
        if(installation.length!=16)throw new IllegalArgumentException("Unresolved Mock installation");
        Map<String,String> fields=fields(policy);
        byte[] seed=hash(installation,fields.getOrDefault("seed","").getBytes(StandardCharsets.UTF_8));
        ByteBuffer random=ByteBuffer.wrap(seed);
        double latitude=number(fields,"latitude",unit(random.getLong())*160-80,-90,90);
        double longitude=number(fields,"longitude",unit(random.getLong())*340-170,-180,180);
        double altitude=number(fields,"altitudeMeters",100,-1000,100000);
        float accuracy=(float)number(fields,"accuracyMeters",5,0.01,100000);
        StringBuilder canonical=new StringBuilder();
        new TreeMap<>(fields).forEach((key,value)->canonical.append(key).append('=').append(value.length()).append(':').append(value).append('\n'));
        String revision=HexFormat.of().formatHex(hash(installation,canonical.toString().getBytes(StandardCharsets.UTF_8)));
        return new MockEnvironment(revision,latitude,longitude,altitude,accuracy);
    }
    public static void validate(Policy policy) {
        Map<String,String> fields=fields(policy);
        number(fields,"latitude",0,-90,90);number(fields,"longitude",0,-180,180);
        number(fields,"altitudeMeters",0,-1000,100000);number(fields,"accuracyMeters",5,0.01,100000);
    }
    public static boolean supports(Resource resource){return SCENE_RESOURCES.contains(resource);}
    public static boolean supportsField(String field){return FIELDS.contains(field);}
    public static Policy edit(Policy policy,Map<String,String> edits,boolean reset){
        if(reset&&!edits.isEmpty()||!reset&&edits.isEmpty())throw new IllegalArgumentException("Provide scene edits or reset");
        if(!FIELDS.containsAll(edits.keySet()))throw new IllegalArgumentException("Unknown synthetic scene field");
        Map<String,String> next=reset?new HashMap<>():new HashMap<>(fields(policy));
        if(reset)next.put("seed",UUID.randomUUID().toString());else next.putAll(edits);
        validateFields(next);
        return policy.withScene(next);
    }
    public static Map<String,String> fields(Policy policy) { return policy.sceneFields(); }
    /** Import old per-operation fragments; conflicting active fragments require one scene edit. */
    static Map<String,String> mergeRuleFields(Map<String,String> saved,
            Map<ResourceAccess,ResourceRule> rules) {
        Map<String,String> fragments = null;
        for (var entry : rules.entrySet()) {
            ResourceRule rule = entry.getValue();
            if (rule.action() != ResourceRule.Action.MOCK || rule.mock().isEmpty()
                    || !supports(entry.getKey().resource())) {
                continue;
            }
            if (fragments == null) fragments = new HashMap<>();
            for (var field : rule.mock().entrySet()) {
                String previous = fragments.putIfAbsent(field.getKey(), field.getValue());
                if (previous != null && !previous.equals(field.getValue())) {
                    throw new IllegalArgumentException("Conflicting scene field: " + field.getKey());
                }
            }
        }
        return finishMergeRuleFields(saved, fragments);
    }

    /** Flat-array overload avoiding operationRules Map construction inside Policy. */
    static Map<String,String> mergeRuleFields(Map<String,String> saved,
            ResourceRule[] rulesByOrdinal) {
        Map<String,String> fragments = null;
        for (int i = 0; i < rulesByOrdinal.length; i++) {
            ResourceRule rule = rulesByOrdinal[i];
            if (rule == null || rule.action() != ResourceRule.Action.MOCK || rule.mock().isEmpty()) {
                continue;
            }
            if (!supports(ResourceAccess.ALL[i].resource())) continue;
            if (fragments == null) fragments = new HashMap<>();
            for (var field : rule.mock().entrySet()) {
                String previous = fragments.putIfAbsent(field.getKey(), field.getValue());
                if (previous != null && !previous.equals(field.getValue())) {
                    throw new IllegalArgumentException("Conflicting scene field: " + field.getKey());
                }
            }
        }
        return finishMergeRuleFields(saved, fragments);
    }

    private static Map<String,String> finishMergeRuleFields(Map<String,String> saved,
            Map<String,String> fragments) {
        if (fragments == null) {
            if (saved.isEmpty()) return Map.of();
            validateFields(saved);
            return Map.copyOf(saved);
        }
        if (saved.isEmpty()) {
            validateFields(fragments);
            return Map.copyOf(fragments);
        }
        Map<String,String> fields = new HashMap<>(saved);
        fields.putAll(fragments);
        validateFields(fields);
        return Map.copyOf(fields);
    }
    static void validateFields(Map<String,String> fields) {
        if(!FIELDS.containsAll(fields.keySet()))throw new IllegalArgumentException("Unknown synthetic scene field");
        if(fields.getOrDefault("seed","").length()>128)throw new IllegalArgumentException("Mock seed too long");
        number(fields,"latitude",0,-90,90);number(fields,"longitude",0,-180,180);
        number(fields,"altitudeMeters",0,-1000,100000);number(fields,"accuracyMeters",5,0.01,100000);
    }
    private static double unit(long bits){return (bits>>>11)*0x1.0p-53;}
    private static double number(Map<String,String> fields,String key,double fallback,double minimum,double maximum) {
        if(!fields.containsKey(key))return fallback;
        double value=Double.parseDouble(fields.get(key));
        if(!Double.isFinite(value)||value<minimum||value>maximum)throw new IllegalArgumentException("Invalid synthetic "+key);
        return value;
    }
    private static byte[] hash(byte[] identity,byte[] fields) {
        try{MessageDigest digest=MessageDigest.getInstance("SHA-256");digest.update(identity);return digest.digest(fields);}
        catch(NoSuchAlgorithmException impossible){throw new AssertionError(impossible);}
    }
}

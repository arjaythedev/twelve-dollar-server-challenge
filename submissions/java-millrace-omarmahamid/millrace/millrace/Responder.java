package millrace;

@FunctionalInterface
public interface Responder {

	void answer(Response response) throws Exception;

}

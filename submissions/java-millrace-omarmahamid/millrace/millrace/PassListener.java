package millrace;

public interface PassListener {

	PassListener NONE = pass -> true;

	boolean readyToSend(Pass pass);

}
